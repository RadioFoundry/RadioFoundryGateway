#!/bin/sh
# SPDX-License-Identifier: MIT
# SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
# No RF: a hibernating TSCC (tier3.md 3.12) on a duplex MMDVM modem alone (tier3-hat.md 3.7), the modem simulated
# (--mmdvm sim-hat). Idle, the TSCC sleeps: the site stops writing and the modem unkeys, but keeps reporting what it
# hears. An air MS's BS_Dwn_Act, heard with no slot grid, wakes it; the modem keys, the site places its slots anew
# and the call goes on; idle again, it sleeps. With a CW ID: one after the site last transmitted, none while it
# sleeps with nothing sent, none at a wake before the waking MS's call, and one lost while asleep tried again; the
# sleep ends a transmission, so an ID goes as the TSCC sleeps when the last is cwid_sleep_s old, and a newer one
# covers it. With cwid_mode dmr the same, the voice ID before the sleep, and none keys the modem from sleep. A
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
site ', "cwid": "N0CALL", "cwid_every_s": 8, "cwid_sleep_s": 0' 1 > "$D/site3.json"
site ', "cwid": "N0CALL", "cwid_every_s": 60, "cwid_sleep_s": 2' 3 > "$D/site4.json"
site ', "cwid": "N0CALL", "cwid_every_s": 12, "cwid_sleep_s": 10' 3 > "$D/site5.json"
site ', "cwid": "N0CALL", "cwid_mode": "dmr", "cwid_every_s": 120, "cwid_sleep_s": 0' 3 > "$D/site6.json"
site ', "cwid": "N0CALL", "cwid_mode": "dmr", "cwid_every_s": 120, "cwid_early_s": 100' 3 > "$D/site7.json"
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
RDOF_SIM_HAT="cwlost=2" run site3.json none 24 log4 &
RDOF_SIM_HAT="cwlost=2,cwlostn=2" run site3.json none 18 log10 &
RDOF_SIM_HAT="offtune=1,idletag=2" run site.json script 32 log5 &
run site4.json none 20 log6 &
run site5.json none 20 log7 &
run site6.json none 20 log8 &
run site7.json none 36 log9 &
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
# the ID at the sleep lost (the modem didn't key for it): tried again, still asleep, and sent
check log4 "tier3: CW ID: the modem didn't key for it; again in" "an ID lost"
sed -n "/the modem didn't key for it/,\$p" "$D/log4" > "$D/after"
grep -q "tier3: CW ID N0CALL" "$D/after" && ! grep -q "keying, the TSCC awake" "$D/after" ||
    { echo "FAIL (log4): the lost ID not tried again while asleep"; fail=1; }
# the ID at the sleep and its retry lost: the next waits the whole period (past the run's end), not sent again at once
check log10 "tier3: CW ID: the modem didn't key for it$" "the retry lost too"
sed -n "/the modem didn't key for it\$/,\$p" "$D/log10" | grep -q "tier3: CW ID N0CALL\|the CW ID: paused" &&
    { echo "FAIL (log10): an ID again at once after the retry failed"; fail=1; }
# the sleep ends a transmission: with the last ID 2 s old, the next goes as the TSCC sleeps, then none while asleep;
# with it newer than 10 s, it covers the sleep: none at the sleep, nor at 12 s while asleep
sed -n '/unkeyed, the TSCC hibernates/,$p' "$D/log6" > "$D/after6"
[ "$(grep -c 'tier3: CW ID N0CALL' "$D/log6")" = 2 ] && [ "$(grep -c 'tier3: CW ID N0CALL' "$D/after6")" = 1 ] &&
    ! grep -q "TSCC woken" "$D/log6" || { echo "FAIL (log6): not one ID at the sleep and none after"; fail=1; }
check log7 "carrier 1 (modem): unkeyed, the TSCC hibernates" "the TSCC hibernates"
[ "$(grep -c 'tier3: CW ID N0CALL' "$D/log7")" = 1 ] ||
    { echo "FAIL (log7): an ID after a recent one, asleep"; fail=1; }
# cwid_mode dmr: none since the start, so the voice ID goes before the sleep; then nothing keys the modem from sleep
for l in log8 log9; do
    sed -n '/TSCC hibernating/,$p' "$D/$l" > "$D/after"
    [ "$(grep -c 'voice ID N0CALL on carrier 1 slot 2: sent' "$D/$l")" = 1 ] && ! grep -q "voice ID" "$D/after" &&
        grep -q "sim-hat: 1 key-ups, 1 unkeys.* 0 CW IDs" "$D/$l" && ! grep -q "TSCC woken" "$D/$l" ||
        { echo "FAIL ($l): not one voice ID before the sleep and the modem unkeyed after"; fail=1; }
done
[ $fail = 0 ] && echo "hibernating TSCC on a modem: all passed" ||
    { for l in log log2 log3 log4 log5 log6 log7 log8 log9 log10; do echo "== $l"; grep "air MS 100000[12]: \|TSCC\|carrier 1 (modem): [a-z]\|CW ID\|voice ID\|exited" "$D/$l" | head -40; done; exit 1; }

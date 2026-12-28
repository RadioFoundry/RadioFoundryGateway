#!/bin/sh
# SPDX-License-Identifier: MIT
# SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
# No RF: a Tier III site on a modem alone (e2e_t3_hat_alone.sh) when the simulated modem fails in the middle of a group
# call (RDOF_SIM_HAT). It starts over with its settings gone, or answers nothing for 5 s: the site sets it up again,
# places its slots again and the next call goes through. Its port goes away: rdofradio ends with an error, for its
# service to start it again. Another run left it keyed: it is on the air all the same. Its transmitter isn't running
# (only its slot clock shows it): the site sets it up again. The host held up between reading its two clocks, for 4, 16
# or 60 ms, early or late: a site on the air is left alone.
#
#   sh host-tests/e2e_t3_hat_faults.sh <dir with rdofradio>
set -u
BIN=$1
D=$(mktemp -d "${TMPDIR:-/tmp}/rdof-t3fault.XXXXXX")
trap 'rm -rf "$D"' EXIT
cat > "$D/box.json" <<'J'
{"version": 3, "name": "hatbox", "id": 9800100, "callsign": "N0CALL", "defaults": {"cc": 2},
 "devices": [{"name": "hat", "kind": "modem", "type": "mmdvm_hs", "port": {"path": "sim-hat"}}],
 "frequencies": [438.5]}
J
cat > "$D/site.json" <<'J'
{"version": 3, "name": "t3hat", "id": 9990123, "callsign": "N0CALL", "defaults": {"cc": 2},
 "devices": [{"name": "hat", "kind": "modem", "type": "mmdvm_hs", "port": {"path": "sim-hat"}, "transmits": ["OUT"]}],
 "frequencies": [{"name": "OUT", "freq": 438.75}, {"name": "IN", "freq": 438.25, "tx": false}],
 "apps": [{"name": "SITE", "type": "tier3", "system": {"model": "small", "net": 5, "site": 2, "par": "ab"},
           "carriers": [{"out": "OUT", "in": "IN", "chan": 1, "tscc": true}],
           "registration": "open", "wide_tg": "1-99999", "timers": {"hang_s": 2},
           "services": {"composite_tscc": true, "composite_late_entry": true}}]}
J
printf '6 1000001 group 1 6000\n26 1000002 group 1 1500\n' > "$D/script"
run() {
    RDOF_SIM_HAT="$1" "$BIN/rdofradio" --allow-tx --mmdvm sim-hat --hat-mark --config "$D/box.json" \
        --tier3 "$D/site.json" --air-ms 2 --sim-tg 1 --sim-script "$D/script" --seconds "$SECS" > "$D/$2" 2>&1
    echo "rdofradio exited $?" >> "$D/$2"
}
SECS=34
run restart=8 restart &
run mute=8-13 mute &
run gone=8 gone &
run keyed=0 keyed &
run damage=2 damage &
run offtune=1 above &
run offtune=-1 below &
SECS=75
run dead=0.5 dead &
run held=4-1 held4 &
run held=16-1 held16 &
run held=60-40 held60 &
wait
fail=0
check() {
    grep -q "$2" "$D/$1" || { echo "FAIL: $1: $3"; fail=1; }
}
for l in restart mute; do
    check $l "rdofradio exited 0" "it runs to the end"
    check $l "carrier 1 (modem): off the air for" "the modem seen off the air"
    [ "$(grep -c "trunk slot [0-9]* is its slot" "$D/$l")" -ge 2 ] || { echo "FAIL: $l: placed again"; fail=1; }
    awk '/off the air for/ { up = 1 } up && /air MS 1000001: payload, .* heard 1000002 -> 1$/ { ok = 1 }
         END { exit !ok }' "$D/$l" || { echo "FAIL: $l: a call after it is back"; fail=1; }
    # the last 10 s report: every burst on its slot
    grep "carrier 1 (modem): [0-9]* written, .* heard out" "$D/$l" | tail -1 | sed 's/.*(modem): //' | awk -v l=$l '
        { n = 1; w = $1; ok = $3; print l ": " $0 }
        END { if (!n || w < 200 || ok + 6 < w) { print "FAIL: " l ": bursts not on their slots"; exit 1 } }' || fail=1
done
check restart "carrier 1 (modem): set up again" "set up again"
check damage "dropped on the control slot: [1-9][0-9]* damaged, 0 of another color code, 0 with no sync" "the damaged counted"
check keyed "dropped on the control slot: 0 damaged, .* 0 more repaired" "none damaged, none counted"
for l in above below; do
    check $l "dropped on the control slot: .* [1-9][0-9]* more repaired" "radios off frequency repaired and counted"
    check $l "air MS 1000001: payload, .* heard 1000002 -> 1$" "a call from a radio off frequency"
done
check keyed "rdofradio exited 0" "it runs to the end"
check dead "its slot clock is +[0-9]* ppm off: it is likely not transmitting: setting it up again" "no RF seen"
[ "$(grep -c "likely not transmitting" "$D/dead")" = 1 ] || { echo "FAIL: dead: said once"; fail=1; }
for l in keyed dead; do
    # what a receiver decodes in the last report: all that was sent
    grep "a receiver heard [0-9]* of ours" "$D/$l" | grep -v aired | tail -1 | awk -v l=$l '
        { for (i = 1; i <= NF; i++) if ($i == "heard") n = $(i + 1) }
        END { print l ": " n + 0 " heard"; if (n < 200) { print "FAIL: " l ": not on the air"; exit 1 } }' || fail=1
done
for l in held4 held16 held60; do
    check $l "sim-hat: 1 key-ups, 1 unkeys" "one key-up held all run"
    grep "ppm off:" "$D/$l" && { echo "FAIL: $l: a site on the air taken for a silent one"; fail=1; }
done
check gone "modem: the port went away" "the lost port said"
check gone "rdofradio exited 1" "it ends with an error"
[ $fail = 0 ] && echo "a modem that fails under a site: all passed" ||
    { for l in restart mute gone keyed dead held4 held16 held60; do echo "== $l"; grep "air MS\|modem\|sim-hat\|exited" "$D/$l" | tail -50; done; exit 1; }

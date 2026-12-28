#!/bin/sh
# SPDX-License-Identifier: MIT
# SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
# No RF: a one-carrier Tier III site on a duplex MMDVM modem alone, no SDR (tier3-hat.md 3.7), the modem
# simulated (--mmdvm sim-hat: 3.6 ppm fast). The slot grid comes from its GET_STATUS, and what the air MSs send reaches
# the site only as the modem's own reports. Three runs at once: registration, a group and an individual call on TS2; the
# composite TSCC (tier3.md 3.19), a second call on TS1; and late entry on that lent slot (as e2e_t3_late.sh). Where
# the simulated modem really sent each burst is checked against where its status said (the "a receiver heard" lines):
# all on their slots.
#
#   sh host-tests/e2e_t3_hat_alone.sh <dir with rdofradio>
set -u
BIN=$1
D=$(mktemp -d "${TMPDIR:-/tmp}/rdof-t3alone.XXXXXX")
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
           "registration": "open", "wide_tg": "1-99999", "timers": {"hang_s": 2}$1}]}
J
}
site "" > "$D/site.json"
site ', "services": {"composite_tscc": true, "composite_late_entry": true}' > "$D/site2.json"
printf '6 1000001 group 1 1500\n10 1000002 private 1000001 1500\n' > "$D/script"
# 1000001's call holds TS2, 1000003's then takes the TSCC's slot
printf '6 1000001 private 1000002 6000\n8 1000003 private 1000004 2000\n' > "$D/script2"
sed 's/"hang_s": 2/"hang_s": 3/' "$D/site2.json" > "$D/site3.json"
printf '5 1000003 off\n6 1000001 group 1 20000\n10 1000002 egroup 2 1500\n11 1000003 on\n' > "$D/script3"
run() {
    "$BIN/rdofradio" --allow-tx --mmdvm sim-hat --hat-mark --config "$D/box.json" --tier3 "$D/$1" --air-ms "$2" \
        --sim-tg 1 --sim-script "$D/$3" --seconds "$4" > "$D/$5" 2>&1 || echo "rdofradio exited $?" >> "$D/$5"
}
run site.json 2 script 16 log &
run site2.json 4 script2 20 log2 &
run site3.json 3 script3 20 log3 &
wait
fail=0
check() {
    grep -q "$2" "$D/$1" || { echo "FAIL: $1: $3"; fail=1; }
}
for l in log log2 log3; do
    grep "rdofradio exited" "$D/$l" && fail=1
    check $l "carrier 1 on the modem alone" "the site runs with no receiver"
    check $l "its slot grid from its own status" "the grid from GET_STATUS"
    check $l "carrier 1 (modem): trunk slot [0-9]* is its slot" "the modem's slots placed on the trunk's"
    check $l "sim-hat: 1 key-ups, 1 unkeys, 0 watchdog drops" "one key-up held all run, unkeyed as it ends"
    # (a loaded machine may skip a slot or be a slot late now and then; none may stay off its slot). Idle TS1 slots
    # left for the AT aren't written: the 16 s run writes about 390
    grep "carrier 1 (modem): [0-9]* written, .* grids" "$D/$l" | sed 's/.*(modem): //' | awk -v l=$l '
        { n = 1; w = $1; ok = $3; off = $7 + $9 + $11; g = $17; print l ": " $0 }
        END { if (!n || w < 300 || ok + 12 < w || off > w / 100) { print "FAIL: " l ": bursts not on their slots"; exit 1 } }' || fail=1
    # every CSBK sent on the TSCC decodes off the air
    grep -A1 "(modem): sent TS1" "$D/$l" | awk -v l=$l '
        /sent TS1/ { s = $7 } /decoded TS1/ { n++; if ($9 + 4 < s || $13 > 0 || s < 50) bad = 1 }
        END { if (!n || bad) { print "FAIL: " l ": CSBKs sent and decoded differ"; exit 1 } }' || fail=1
    # the short LC off the air: every cycle as written, but for the one the modem started before the slots were placed.
    # A slot a loaded machine skips can cost one more: with nothing queued as a cycle starts, the modem sends the Null
    # short LC. (2 skipped are the placing's own, never where the simulated modem's cycle starts.)
    grep "(modem): .* skipped, .* heard out\|short LC cycles" "$D/$l" | awk -v l=$l '
        { for (i = 1; i <= NF; i++) {
              if ($i == "skipped,") sk += $(i - 1)
              if ($i == "cycles") {
                  on = $(i + 1); late = $(i + 4); null = $(i + 8); other = $(i + 10); bad += late + null + other }
          } }
        /short LC cycles/ {
            print l ": short LC cycles: " on " as written, " late + 0 " late, " null + 0 " Null, " other + 0 " else"
            if (on < 50) few = 1 }
        END { late_skips = sk > 2 ? sk - 2 : 0
              if (on == "" || few || bad > 1 + late_skips) {
                  print "FAIL: " l ": the short LC, " late_skips " slots skipped"; exit 1 } }' || fail=1
    # the modem's real air time against the status's
    grep "a receiver heard" "$D/$l" | awk -v l=$l '
        { for (i = 1; i <= NF; i++) { if ($i == "heard") n += $(i + 1); if ($i == "ours:") o += $(i + 1);
              if ($i == "rest") { a = $(i + 1) + 0; b = $(i + 3) + 0; if (a < -5 || b > 5) wide = 1 } } }
        END { print l ": " n + 0 " checked on air, " o + 0 " off their slot";
              if (n < 250 || o > n / 100 || wide) { print "FAIL: " l ": the slot clock from the status"; exit 1 } }' || fail=1
    grep "(modem): status .* it heard" "$D/$l" | awk -v l=$l '
        { for (i = 1; i <= NF; i++) if ($i == "heard") { n += $(i + 1); t += $(i + 3); u += $(i + 11) } }
        END { if (n < 10) { print "FAIL: " l ": the modem heard " n + 0 " inbound"; exit 1 } }' || fail=1
    grep -o "as the controller's [0-9]* of [0-9]*" "$D/$l" | awk '{ s += $4; n += $6 } END { exit !(n > 100 && s >= n * 0.98) }' ||
        { echo "FAIL: $l: an AT not the controller's"; fail=1; }
done
check log "air MS 1000001: idle, registered" "1000001 registers"
check log "air MS 1000002: idle, registered" "1000002 registers"
check log "air MS 1000002: payload, registered on ch 1; .* heard 1000001 -> 1$" "1000002 follows 1000001's group call"
check log "air MS 1000001: idle, registered on ch 0; calls 1 done" "1000001's group call ends done"
check log "air MS 1000002: idle, registered on ch 0; calls 1 done" "1000002's individual call ends done"
check log2 "air MS 1000002: payload, registered on ch 1; .* heard 1000001 -> 1000002" "1000001's call on TS2"
check log2 "composite TSCC: the control slot carries a call" "the TSCC's slot lent"
check log2 "air MS 1000004: payload, registered on ch 0; .* heard 1000003 -> 1000004" "1000003's call on the TSCC's slot"
check log2 "composite TSCC: the control channel again" "the TSCC back"
check log2 "air MS 1000003: idle, registered on ch 0; calls 1 done" "1000003's call done"
check log2 "air MS 1000001: idle, registered on ch 0; calls 1 done" "1000001's call done"
awk '/composite TSCC: the control slot carries a call/ { lent = 1 }
     /composite TSCC: the control channel again/ { lent = 0 }
     /air MS 1000003: payload, registered on ch 1; .* heard 1000001 -> 1$/ { ok = lent; exit } END { exit !ok }' "$D/log3" ||
    { echo "FAIL: log3: 1000003 joins 1000001's call from the lent slot's late entry"; fail=1; }
[ $fail = 0 ] && echo "site on a modem alone: all passed" ||
    { for l in log log2 log3; do echo "== $l"; grep "air MS\|tier3\|modem\|sim-hat" "$D/$l" | head -60; done; exit 1; }

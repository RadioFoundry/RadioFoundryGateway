#!/bin/sh
# SPDX-License-Identifier: MIT
# SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
# No RF: a Tier III site's Local_Time (tier3.md 3.2). On the SDR, on the UTC slot grid, with the host clock synced
# (RDOF_SIM_CLOCK=1) and a time_zone with daylight saving time, an air MS hears the local time and offset the host
# itself gives. With the clock not synced there is none. On the modem (time_zone in the box's settings, beside
# ntp), from the synced host clock.
#
#   sh host-tests/e2e_t3_local_time.sh <dir with rdofradio>
set -u
BIN=$1
D=$(mktemp -d "${TMPDIR:-/tmp}/rdof-t3time.XXXXXX")
trap 'rm -rf "$D"' EXIT
TZS="EST5EDT,M3.2.0,M11.1.0"
cat > "$D/sdr.json" <<J
{"version": 3, "name": "t3time", "id": 9990124, "callsign": "N0CALL", "defaults": {"cc": 2}, "time_zone": "$TZS",
 "devices": [{"name": "sdr", "kind": "sdr", "driver": "iio", "match": {"uri": "local:"}, "tx": {}, "transmits": ["OUT"]}],
 "frequencies": [{"name": "OUT", "freq": 438.25}, {"name": "IN", "freq": 433.25, "tx": false}],
 "apps": [{"name": "SITE", "type": "tier3", "system": {"model": "small", "net": 5, "site": 1, "par": "ab"},
           "carriers": [{"out": "OUT", "in": "IN", "chan": 1, "tscc": true}], "registration": "open",
           "broadcast": {"local_time_s": 1}}]}
J
cat > "$D/site.json" <<J
{"version": 3, "name": "t3hat", "id": 9990123, "callsign": "N0CALL", "defaults": {"cc": 2},
 "devices": [{"name": "hat", "kind": "modem", "type": "mmdvm_hs", "port": {"path": "sim-hat"}, "transmits": ["OUT"]}],
 "frequencies": [{"name": "OUT", "freq": 438.75}, {"name": "IN", "freq": 438.25, "tx": false}],
 "apps": [{"name": "SITE", "type": "tier3", "system": {"model": "small", "net": 5, "site": 2, "par": "ab"},
           "carriers": [{"out": "OUT", "in": "IN", "chan": 1, "tscc": true}], "registration": "open"}]}
J
cat > "$D/box.json" <<J
{"version": 3, "name": "hatbox", "id": 9800100, "callsign": "N0CALL", "defaults": {"cc": 2}, "time_zone": "$TZS",
 "devices": [{"name": "hat", "kind": "modem", "type": "mmdvm_hs", "port": {"path": "sim-hat"}}],
 "frequencies": [438.5]}
J
sdr() {
    "$BIN/rdofradio" --file /dev/zero,/dev/null -r 288000 --allow-tx --config "$D/sdr.json" --air-ms 1 \
        --seconds 8 > "$D/$1" 2>&1
}
# the offset as the site says it (UTC-04:00) and HH:MM, by the host's own zone code, before and after the run
off() { TZ=$TZS date +%z | sed 's/^\(...\)\(..\)$/\1:\2/'; }
hm0=$(TZ=$TZS date +%H:%M)
o0=$(off)
RDOF_SIM_CLOCK=1 sdr log
hm1=$(TZ=$TZS date +%H:%M)
o1=$(off)
RDOF_SIM_CLOCK=0 sdr log2
RDOF_SIM_CLOCK=1 "$BIN/rdofradio" --allow-tx --mmdvm sim-hat --config "$D/box.json" --tier3 "$D/site.json" \
    --seconds 5 > "$D/log3" 2>&1
# restarted (execvp) from a run with a time_zone, into one without: the zone it first started with, not the last
sed 's/, "time_zone": "[^"]*"//' "$D/box.json" > "$D/box2.json"
TZ=$TZS RDOF_TZ_OS="=UTC0" RDOF_SIM_CLOCK=1 "$BIN/rdofradio" --allow-tx --mmdvm sim-hat --config "$D/box2.json" \
    --tier3 "$D/site.json" --seconds 2 > "$D/log4" 2>&1
# a zone name the OS has no file for: the C library would take it as UTC, so none
sed 's|"time_zone": "[^"]*"|"time_zone": "Nowhere/Town"|' "$D/box.json" > "$D/box3.json"
RDOF_SIM_CLOCK=1 "$BIN/rdofradio" --allow-tx --mmdvm sim-hat --config "$D/box3.json" --tier3 "$D/site.json" \
    --seconds 2 > "$D/log5" 2>&1
# no --config: the --tier3 file's time_zone
sed 's|"callsign": "N0CALL",|"callsign": "N0CALL", "time_zone": "UTC0",|' "$D/site.json" > "$D/site6.json"
RDOF_SIM_CLOCK=1 "$BIN/rdofradio" --allow-tx --mmdvm sim-hat --rx 438.5 --tx 438.5 --tier3 "$D/site6.json" \
    --seconds 2 > "$D/log6" 2>&1
fail=0
grep -q "time zone: UTC0 (" "$D/log6" || { echo "FAIL: the --tier3 file's time_zone not taken"; fail=1; }
grep -q "WARNING: time_zone \"Nowhere/Town\" isn't known here" "$D/log5" ||
    { echo "FAIL: unknown zone not said"; fail=1; }
grep -q "Local_Time: none: time_zone isn't known here" "$D/log5" ||
    { echo "FAIL: Local_Time with an unknown zone"; fail=1; }
grep -q "time zone: the OS's (UTC, UTC+0000 now)" "$D/log4" || { echo "FAIL: the first zone not restored"; fail=1; }
grep -q "time zone: $TZS (E[SD]T, UTC-0[45]00 now)" "$D/log" || { echo "FAIL: time_zone not taken"; fail=1; }
grep -q "Local_Time: UTC$o0, each at its slot's UTC time\|Local_Time: UTC$o1, each at its slot's UTC time" "$D/log" ||
    { echo "FAIL: the SDR site's Local_Time not on the grid's time, UTC$o0"; fail=1; }
l=$(grep -o "air MS 1000001: Local_Time [0-9:]* UTC.*" "$D/log")
case "$l" in
*" $hm0:"??" UTC$o0" | *" $hm1:"??" UTC$o1") ;;
*) echo "FAIL: the air MS heard '$l', not $hm0 or $hm1 UTC$o0"; fail=1 ;;
esac
grep -q "Local_Time: none until the host clock is synced to UTC" "$D/log2" ||
    { echo "FAIL: not synced not said"; fail=1; }
grep -q "air MS 1000001: Local_Time" "$D/log2" && { echo "FAIL: a Local_Time with the clock not synced"; fail=1; }
grep -q "Local_Time: UTC-0[45]:00, from the synced host clock" "$D/log3" ||
    { echo "FAIL: the modem site's Local_Time"; fail=1; }
[ $fail = 0 ] && echo "a site's Local_Time: all passed" && exit 0
for f in log log2 log3 log4 log5 log6; do
    echo "== $f"
    grep -i "time\|slot grid\|air MS\|tier3:" "$D/$f" | head -20
done
exit 1

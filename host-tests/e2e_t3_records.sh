#!/bin/sh
# SPDX-License-Identifier: MIT
# SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
# No RF, no network: a trunked site with --state-dir keeps its registrations through a restart (tier3.md 6.2). Two
# simulated MSs register and the site writes records.json; the site restarts with a third MS and reads the two back,
# with their registration times, leaving out a record that has expired and a line that isn't one. A directory of its
# own others can write in is made 0700 and used; a link to one isn't used.
#
#   sh host-tests/e2e_t3_records.sh <dir with rdofradio>
set -u
BIN=$1
D=$(mktemp -d "${TMPDIR:-/tmp}/rdof-t3rec.XXXXXX")
trap 'rm -rf "$D"' EXIT
cat > "$D/site.json" <<'J'
{"version": 3, "name": "t3rec", "id": 9990123, "callsign": "N0CALL", "defaults": {"cc": 2},
 "devices": [{"name": "sdr", "kind": "sdr", "driver": "iio", "match": {"uri": "local:"}, "tx": {}, "transmits": ["OUT"]}],
 "frequencies": [{"name": "OUT", "freq": 438.25}, {"name": "IN", "freq": 433.25, "tx": false}],
 "apps": [{"name": "SITE", "type": "tier3", "system": {"model": "small", "net": 5, "site": 1, "par": "ab"},
           "carriers": [{"out": "OUT", "in": "IN", "chan": 1, "tscc": true}], "registration": "open"}]}
J
S=$D/state
fail=0
"$BIN/rdofradio" --config "$D/site.json" --sim-air 2 --sim-id 1000001 --state-dir "$S" --seconds 6 > "$D/a.log" 2>&1
[ "$(grep -c '"how":"register"' "$S/records.json" 2>/dev/null)" = 2 ] &&
    grep -q '"id":1000001,' "$S/records.json" && grep -q '"id":1000002,' "$S/records.json" ||
    { echo "FAIL: the two registrations not written"; cat "$S/records.json" 2>/dev/null; fail=1; }
[ -e "$S/records.json.new" ] && { echo "FAIL: the temporary file left"; fail=1; }
echo '{"id":1000009,"at":"2020-01-01T00:00:00.000Z","exp":"2020-01-01T04:00:00.000Z","how":"register","tg":[9],"sub":9}' \
    >> "$S/records.json"
echo '{"id":1000008,"at":"2026-01-02T03:04:05.000Z","exp":"2099-01-01T00:00:00.000Z","how":"register","tg":[9],"sub":9}' \
    >> "$S/records.json"
echo 'not a record' >> "$S/records.json"
reg1=$(grep '"id":1000001,' "$S/records.json" | sed -n 's/.*"reg":"\([^"]*\)".*/\1/p')
case $reg1 in 20[2-9]*) ;; *) echo "FAIL: no registration time written: '$reg1'"; fail=1 ;; esac
"$BIN/rdofradio" --config "$D/site.json" --sim-air 1 --sim-id 3000001 --state-dir "$S" --seconds 4 > "$D/b.log" 2>&1
grep -q "tier3: 3 registrations from $S/records.json" "$D/b.log" ||
    { echo "FAIL: the records not read back (three, the expired one left out)"; fail=1; }
grep -q "tier3: records file: " "$D/b.log" || { echo "FAIL: the bad line not said"; fail=1; }
for id in 1000001 1000002 3000001; do
    grep -q "\"id\":$id," "$S/records.json" || { echo "FAIL: $id not kept"; fail=1; }
done
grep -q '"id":1000009,' "$S/records.json" && { echo "FAIL: the expired record kept"; fail=1; }
grep -q "\"id\":1000001,.*\"reg\":\"$reg1\"" "$S/records.json" ||
    { echo "FAIL: 1000001's registration time not kept through the restart ($reg1)"; fail=1; }
grep -q '"id":1000008,.*"reg":"2026-01-02T03:04:05.000Z"' "$S/records.json" ||
    { echo "FAIL: a record with no registration time: not its last heard"; fail=1; }
grep -q "mass re-registration" "$D/b.log" && { echo "FAIL: a mass re-registration for a record read back"; fail=1; }
# a directory of its own that others can write in: made 0700, then used
mkdir -m 0777 "$D/open" && chmod 0777 "$D/open"
"$BIN/rdofradio" --config "$D/site.json" --sim-air 1 --sim-id 3000002 --state-dir "$D/open" --seconds 4 > "$D/open.log" 2>&1
grep -q "state-dir $D/open: others could write in it: now 0700" "$D/open.log" || { echo "FAIL: open not said"; fail=1; }
[ "$(stat -c %a "$D/open" 2>/dev/null || stat -f %Lp "$D/open")" = 700 ] || { echo "FAIL: open not made 0700"; fail=1; }
grep -q '"id":3000002,' "$D/open/records.json" 2>/dev/null || { echo "FAIL: open not used"; fail=1; }
# a link to a directory: not used, nothing written through it
ln -s "$S" "$D/link"
"$BIN/rdofradio" --config "$D/site.json" --sim-air 1 --sim-id 3000003 --state-dir "$D/link" --seconds 3 > "$D/link.log" 2>&1
grep -q "state-dir $D/link: not a directory of this user's" "$D/link.log" || { echo "FAIL: the link not refused"; fail=1; }
grep -q '"id":3000003,' "$S/records.json" && { echo "FAIL: written through the link"; fail=1; }
[ $fail = 0 ] && echo "a site's registrations through a restart: all passed" ||
    { cat "$D/a.log" "$D/b.log" "$D/open.log"; exit 1; }

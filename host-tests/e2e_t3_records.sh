#!/bin/sh
# SPDX-License-Identifier: MIT
# SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
# No RF, no network: a trunked site with --state-dir keeps its registrations through a restart (tier3.md 6.2). Two
# simulated MSs register and the site writes its <node>.records.json; the site restarts with a third MS and reads the
# two back, with their registration times and a radio's talkgroup list, leaving out a record that has expired, a list
# with no record and a line that isn't one. A directory of its own only its group can write in is made 0700 and used,
# a link to one of its own too; one anyone can write in (as /tmp), or a link to it, isn't. Two sites in one directory
# each keep their own file.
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
[ "$(grep -c '"how":"register"' "$S/t3rec.records.json" 2>/dev/null)" = 2 ] &&
    grep -q '"id":1000001,' "$S/t3rec.records.json" && grep -q '"id":1000002,' "$S/t3rec.records.json" ||
    { echo "FAIL: the two registrations not written"; cat "$S/t3rec.records.json" 2>/dev/null; fail=1; }
[ -e "$S/t3rec.records.json.new" ] && { echo "FAIL: the temporary file left"; fail=1; }
echo '{"id":1000009,"at":"2020-01-01T00:00:00.000Z","exp":"2020-01-01T04:00:00.000Z","how":"register","tg":[9],"sub":9}' \
    >> "$S/t3rec.records.json"
echo '{"id":1000008,"at":"2026-01-02T03:04:05.000Z","exp":"2099-01-01T00:00:00.000Z","how":"register","tg":[9],"sub":9}' \
    >> "$S/t3rec.records.json"
echo '{"list":1000008,"sub":[9,91],"dgna":[]}' >> "$S/t3rec.records.json"
echo '{"list":1000007,"sub":[92],"dgna":[]}' >> "$S/t3rec.records.json"
echo 'not a record' >> "$S/t3rec.records.json"
reg1=$(grep '"id":1000001,' "$S/t3rec.records.json" | sed -n 's/.*"reg":"\([^"]*\)".*/\1/p')
case $reg1 in 20[2-9]*) ;; *) echo "FAIL: no registration time written: '$reg1'"; fail=1 ;; esac
"$BIN/rdofradio" --config "$D/site.json" --sim-air 1 --sim-id 3000001 --state-dir "$S" --seconds 4 > "$D/b.log" 2>&1
grep -q "tier3: 3 registrations (1 with a talkgroup list) from $S/t3rec.records.json" "$D/b.log" ||
    { echo "FAIL: the records not read back (three, the expired one left out; one list, none for no record)"; fail=1; }
grep -q '^{"list":1000008,"sub":\[9,91,0,0,0,0,0\],' "$S/t3rec.records.json" ||
    { echo "FAIL: 1000008's talkgroup list not kept through the restart"; fail=1; }
grep -q '"list":1000007,' "$S/t3rec.records.json" && { echo "FAIL: a list with no record kept"; fail=1; }
grep -q "tier3: records file: " "$D/b.log" || { echo "FAIL: the bad line not said"; fail=1; }
for id in 1000001 1000002 3000001; do
    grep -q "\"id\":$id," "$S/t3rec.records.json" || { echo "FAIL: $id not kept"; fail=1; }
done
grep -q '"id":1000009,' "$S/t3rec.records.json" && { echo "FAIL: the expired record kept"; fail=1; }
grep -q "\"id\":1000001,.*\"reg\":\"$reg1\"" "$S/t3rec.records.json" ||
    { echo "FAIL: 1000001's registration time not kept through the restart ($reg1)"; fail=1; }
grep -q '"id":1000008,.*"reg":"2026-01-02T03:04:05.000Z"' "$S/t3rec.records.json" ||
    { echo "FAIL: a record with no registration time: not its last heard"; fail=1; }
grep -q "mass re-registration" "$D/b.log" && { echo "FAIL: a mass re-registration for a record read back"; fail=1; }
mode() { stat -c %a "$1" 2>/dev/null || stat -f %Lp "$1"; }
# a directory of its own only its group can write in (umask 002): made 0700, then used
mkdir -m 0775 "$D/open" && chmod 0775 "$D/open"
"$BIN/rdofradio" --config "$D/site.json" --sim-air 1 --sim-id 3000002 --state-dir "$D/open" --seconds 4 > "$D/open.log" 2>&1
grep -q "state-dir $D/open: its group could write in it: now 0700" "$D/open.log" || { echo "FAIL: open not said"; fail=1; }
[ "$(mode "$D/open")" = 700 ] || { echo "FAIL: open not made 0700"; fail=1; }
grep -q '"id":3000002,' "$D/open/t3rec.records.json" 2>/dev/null || { echo "FAIL: open not used"; fail=1; }
# one anyone can write in (as /tmp): not used, and left as it was
mkdir "$D/shared" && chmod 1777 "$D/shared"
"$BIN/rdofradio" --config "$D/site.json" --sim-air 1 --sim-id 3000004 --state-dir "$D/shared" --seconds 3 > "$D/shared.log" 2>&1
grep -q "state-dir $D/shared: a directory anyone can write in; nothing kept" "$D/shared.log" ||
    { echo "FAIL: shared not refused"; fail=1; }
[ "$(ls -ld "$D/shared" | cut -c1-10)" = drwxrwxrwt ] || { echo "FAIL: shared changed ($(ls -ld "$D/shared"))"; fail=1; }
ls "$D/shared" | grep -q . && { echo "FAIL: written in shared"; fail=1; }
# another site in the same directory: its own file, neither reads the other's radios
sed 's/"name": "t3rec"/"name": "t3other"/' "$D/site.json" > "$D/other.json"
"$BIN/rdofradio" --config "$D/other.json" --sim-air 1 --sim-id 4000001 --state-dir "$S" --seconds 4 > "$D/other.log" 2>&1
grep -q '"id":4000001,' "$S/t3other.records.json" 2>/dev/null || { echo "FAIL: the other site's own file"; fail=1; }
grep -q '"id":4000001,' "$S/t3rec.records.json" && { echo "FAIL: the other site's radio in this one's file"; fail=1; }
grep -q "registrations from $S/t3rec" "$D/other.log" && { echo "FAIL: the other site read this one's"; fail=1; }
# a link to a directory of its own: used; one to a directory anyone can write in: not used
ln -s "$S" "$D/link"
"$BIN/rdofradio" --config "$D/site.json" --sim-air 1 --sim-id 3000003 --state-dir "$D/link" --seconds 4 \
    > "$D/link.log" 2>&1
grep -q '"id":3000003,' "$S/t3rec.records.json" || { echo "FAIL: the link to its own directory not used"; fail=1; }
ln -s "$D/shared" "$D/link2"
"$BIN/rdofradio" --config "$D/site.json" --sim-air 1 --sim-id 3000005 --state-dir "$D/link2" --seconds 3 \
    > "$D/link2.log" 2>&1
grep -q "state-dir $D/link2: a directory anyone can write in; nothing kept" "$D/link2.log" ||
    { echo "FAIL: the link to shared not refused"; fail=1; }
ls "$D/shared" | grep -q . && { echo "FAIL: written in shared through the link"; fail=1; }
# a file in place of a directory: not used
: > "$D/afile"
"$BIN/rdofradio" --config "$D/site.json" --sim-air 1 --sim-id 3000006 --state-dir "$D/afile" --seconds 3 \
    > "$D/afile.log" 2>&1
grep -q "state-dir $D/afile: not a directory of this user's or root's" "$D/afile.log" ||
    { echo "FAIL: a file not refused"; fail=1; }
[ $fail = 0 ] && echo "a site's registrations through a restart: all passed" ||
    { cat "$D/a.log" "$D/b.log" "$D/open.log"; exit 1; }

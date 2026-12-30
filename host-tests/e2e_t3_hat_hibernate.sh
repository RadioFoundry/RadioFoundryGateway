#!/bin/sh
# SPDX-License-Identifier: MIT
# SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
# No RF: a hibernating TSCC (tier3.md 3.12) on a duplex MMDVM modem alone (tier3-hat.md 3.7), the modem simulated
# (--mmdvm sim-hat). Idle, the TSCC sleeps: the site stops writing and the modem unkeys, but keeps reporting what it
# hears. An air MS's BS_Dwn_Act, heard with no slot grid, wakes it; the modem keys, the site places its slots anew
# and the call goes on; idle again, it sleeps. With a CW ID: one after the site last transmitted, none while it
# sleeps with nothing sent.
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
           "services": {"hibernate_s": 3}$1}]}
J
}
site "" > "$D/site.json"
site ', "cwid": "N0CALL", "cwid_every_s": 6' > "$D/site2.json"
printf '14 1000001 group 1 1500\n' > "$D/script"
run() {
    "$BIN/rdofradio" --allow-tx --mmdvm sim-hat --config "$D/box.json" --tier3 "$D/$1" --air-ms 2 --sim-tg 1 \
        --sim-script "$D/script" --seconds "$2" > "$D/$3" 2>&1 || echo "rdofradio exited $?" >> "$D/$3"
}
run site.json 32 log &
run site2.json 34 log2 &
wait
fail=0
check() {
    grep -q "$2" "$D/$1" || { echo "FAIL ($1): $3"; fail=1; }
}
for l in log log2; do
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
    if grep -q "off the air for\|likely not transmitting" "$D/$l"; then
        echo "FAIL ($l): asleep taken for a modem gone down"; fail=1
    fi
done
# IDs: at the start, after the first sleep (it transmitted since), after the call; none in between while asleep
ids=$(grep -c "tier3: CW ID N0CALL" "$D/log2")
[ "$ids" -ge 2 ] && [ "$ids" -le 4 ] || { echo "FAIL (log2): $ids CW IDs in 34 s at 6 s, asleep most of it"; fail=1; }
[ $fail = 0 ] && echo "hibernating TSCC on a modem: all passed" ||
    { for l in log log2; do echo "== $l"; grep "air MS 100000[12]: \|TSCC\|carrier 1\|CW ID\|exited" "$D/$l" | head -40; done; exit 1; }

#!/bin/sh
# SPDX-License-Identifier: MIT
# SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
# No RF: rdofradio on a simulated SDR that takes only an SX1255's rates. A call to the parrot on 438.5 is in what it
# hears; the echo has to be in what it sends, every burst on the 60 ms grid. The rate is its own pick, then -r's; a
# multiple of 48000 runs with no resampler. Then what it says of rates it can't use.
#
#   sh host-tests/e2e_devrate.sh <dir with rdofradio, rdof_devrate_tests>
set -u
BIN=$1
D=$(mktemp -d "${TMPDIR:-/tmp}/rdof-e2e.XXXXXX")
trap 'rm -rf "$D"' EXIT
fail=0
cat > "$D/cfg.json" <<EOF
{"version": 3, "callsign": "N0CALL", "id": 9800100, "defaults": {"cc": 1}, "ntp": {"servers": ""},
 "devices": [{"name": "sdr", "kind": "sdr", "driver": "soapy", "tx": {}}], "frequencies": [438.5],
 "apps": [{"type": "parrot", "tg": 9990}]}
EOF
need() { grep -q -e "$2" "$1" || { echo "FAIL: no '$2' in $(basename "$1"):"; cat "$1"; fail=1; }; }
radio() { "$BIN/rdofradio" --sim-sdr --allow-tx --config "$D/cfg.json" "$@" > "$D/out" 2>&1; }

# The device's rate, the receiver's, and the arguments. The simulated SDR runs at the wall clock's pace: a host that
# stalls lets its stream run dry and bursts go missing, resampler or not. The count is checked on a run with none of
# that, of three; test_devrate.c checks it in virtual time.
run() {
    dev=$1 rx=$2
    shift 2
    "$BIN/rdof_devrate_tests" --call "$D/call.cu8" "$dev" || { echo "FAIL: no recording"; exit 1; }
    for try in 1 2 3; do
        radio --sim-iq "$D/call.cu8:438.55" --sim-tx "$D/tx.cf32" --seconds 9 "$@"
        "$BIN/rdof_devrate_tests" --hear "$dev" < "$D/tx.cf32" > "$D/heard"
        dry=$(sed -n 's/.*ran dry \([0-9]*\) times.*/\1/p' "$D/out")
        [ "${dry:-1}" = 0 ] && break
    done
    rm -f "$D/call.cu8" "$D/tx.cf32"
    if [ "$dev" = "$rx" ]; then
        grep -q resampled "$D/out" && { echo "FAIL: $dev S/s went through a resampler"; fail=1; }
    else
        need "$D/out" "receiver: $rx S/s, resampled from the device's $dev"
    fi
    need "$D/heard" '"dst_id":9990,'
    if [ "${dry:-1}" = 0 ]; then
        sent=$(sed -n 's/.*modem: \([0-9]*\) bursts sent.*/\1/p' "$D/out")
        [ "${sent:-0}" -ge 20 ] || { echo "FAIL: ${sent:-no} bursts sent"; cat "$D/out"; fail=1; }
        got=$(sed -n 's/^heard \([0-9]*\) bursts, 0 off .*/\1/p' "$D/heard") # two short at most, with no resampler too
        [ "${got:-0}" -ge $((${sent:-0} - 2)) ] || { echo "FAIL: $sent bursts sent"; cat "$D/heard"; fail=1; }
    else
        echo "$dev S/s: this host stalled each time: the bursts weren't counted"
    fi
    echo "$dev S/s: $(tail -1 "$D/heard")"
}
SX=25000,50000,75000,150000,300000,600000
run 600000 576000 --sim-rates $SX
run 300000 288000 --sim-rates $SX -r 300000
run 576000 576000 -r 576000

radio --sim-rates 25000,50000,75000 --seconds 1 && { echo "FAIL: it ran at under 96000 S/s"; fail=1; }
need "$D/out" "none of this device's rates runs the receiver (96000 S/s or more"
radio -r 50000 --seconds 1 && { echo "FAIL: -r 50000 ran"; fail=1; }
need "$D/out" "-r 50000: the receiver can't run on it (96000 S/s or more"
exit $fail

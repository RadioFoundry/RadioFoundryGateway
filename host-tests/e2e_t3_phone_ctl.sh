#!/bin/sh
# SPDX-License-Identifier: MIT
# SPDX-FileCopyrightText: 2026 The RadioFoundry Gateway authors
# No RF: t3phone_peer.py's --control line (what a HIL test drives) against a Tier III site on a file device. The line
# calls MS 1000002 with a caller's number, plays the site's audio back (echo), reports the call, and hangs up (BYE);
# a call to MS 1000001 is cancelled while it rings (CANCEL, 487); MS 1000001 dials 5550123, and the status names it.
#
#   sh host-tests/e2e_t3_phone_ctl.sh <dir with rdofradio> [base port]
set -u
BIN=$1 P=${2:-47331}
D=$(mktemp -d "${TMPDIR:-/tmp}/rdof-t3phc.XXXXXX")
trap 'kill $PEER $SITE 2>/dev/null; rm -rf "$D"' EXIT
HERE=$(cd "$(dirname "$0")" && pwd)
SIP=$((P + 5)) RTP=$(((P + 7) / 2 * 2)) CTL=$((P + 9))
cat > "$D/site.json" <<J
{"version": 3, "name": "t3phc", "id": 9990123, "callsign": "N0CALL", "defaults": {"cc": 2},
 "devices": [{"name": "sdr", "kind": "sdr", "driver": "iio", "match": {"uri": "local:"}, "tx": {"carriers": 2},
              "transmits": ["A-OUT", "B-OUT"]}],
 "frequencies": [{"name": "A-OUT", "freq": 438.75}, {"name": "A-IN", "freq": 438.25, "tx": false},
                 {"name": "B-OUT", "freq": 438.625}, {"name": "B-IN", "freq": 438.375, "tx": false}],
 "apps": [{"name": "SITE", "type": "tier3", "system": {"model": "small", "net": 5, "site": 1, "par": "ab"},
           "carriers": [{"out": "A-OUT", "in": "A-IN", "chan": 1, "tscc": true},
                        {"out": "B-OUT", "in": "B-IN", "chan": 2}],
           "registration": "open", "wide_tg": "1-99999", "timers": {"hang_s": 2},
           "phone": {"sip": {"server": "127.0.0.1", "port": $P, "domain": "sip.example.com", "user": "site1",
                             "password": "secret", "local_port": $SIP, "rtp_port": $RTP},
                     "vocoder": "127.0.0.1:$((P + 3))", "ring_s": 20}}]}
J
printf '22 1000001 phone 5550123 3000\n' > "$D/script"
python3 "$HERE/t3phone_peer.py" $P $SIP 0 0 0 --control $CTL > "$D/peer" 2>&1 &
PEER=$!
sleep 0.3
"$BIN/rdofradio" --file /dev/zero,/dev/null -r 240000 --allow-tx --config "$D/site.json" --air-ms 2 --sim-tg 1 \
    --sim-script "$D/script" --seconds 32 > "$D/log" 2>&1 &
SITE=$!
ctl() { # request: the answer into the file named by the second argument
    python3 "$HERE/t3phone_peer.py" ctl 127.0.0.1:$CTL "$1" >> "$D/${2:-ctl}" 2>&1
}
sleep 6
ctl '{"op": "call", "to": "1000002", "cli": "5550100"}'
sleep 3
ctl '{"op": "echo", "on": true}'
sleep 3
ctl '{"op": "status"}' st1
ctl '{"op": "bye"}'
sleep 3
ctl '{"op": "echo", "on": false}'
ctl '{"op": "parrot", "on": true}' parrot
ctl '{"op": "parrot", "on": false}' parrot
ctl '{"op": "call", "to": "1000001"}'
ctl '{"op": "cancel"}'
sleep 3
ctl '{"op": "status"}' st2
sleep 9
ctl '{"op": "status"}' st3
ctl '{"op": "nope"}' bad
wait $SITE 2>/dev/null
# the site's own call cancelled while the line rings (as when the MS gives up): this script plays the site (digest,
# INVITE, CANCEL, the 487's ACK); the call must end cancelled, not come up, and get no RTP
python3 - $P $SIP $CTL > "$D/sitecancel" 2>&1 <<'P'
import hashlib, json, socket, sys, time
base, port, ctl = int(sys.argv[1]), int(sys.argv[2]), int(sys.argv[3])
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
s.bind(("127.0.0.1", port))
s.settimeout(2)
r = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
r.bind(("127.0.0.1", 0))
r.settimeout(0.2)
def msg(method, cseq, extra="", to_tag="", body=""):
    return ("%s sip:5550199@127.0.0.1:%d SIP/2.0\r\nVia: SIP/2.0/UDP 127.0.0.1:%d;branch=z9hG4bKsc1\r\n"
            "From: <sip:site1@sip.example.com>;tag=st\r\nTo: <sip:5550199@sip.example.com>%s\r\nCall-ID: sc1@site\r\n"
            "CSeq: %d %s\r\nContact: <sip:site1@127.0.0.1:%d>\r\n%sContent-Length: %d\r\n\r\n%s"
            % (method, base, port, to_tag, cseq, method, port, extra, len(body), body)).encode()
def recv(want):
    while True:
        d = s.recv(4096).decode()
        if want in d.split("\r\n")[0] or want in d:
            return d
sdp = "v=0\r\nc=IN IP4 127.0.0.1\r\nm=audio %d RTP/AVP 0\r\n" % r.getsockname()[1]
s.sendto(msg("INVITE", 1, body=sdp), ("127.0.0.1", base))
d = recv("407")
nonce = d.split('nonce="')[1].split('"')[0]
ha1 = hashlib.md5(b"site1:sip.example.com:secret").hexdigest()
ha2 = hashlib.md5(b"INVITE:sip:5550199@sip.example.com").hexdigest()
resp = hashlib.md5(("%s:%s:%s" % (ha1, nonce, ha2)).encode()).hexdigest()
auth = ('Proxy-Authorization: Digest username="site1", realm="sip.example.com", nonce="%s", '
        'uri="sip:5550199@sip.example.com", response="%s"\r\n' % (nonce, resp))
s.sendto(msg("INVITE", 2, auth, body=sdp), ("127.0.0.1", base))
recv("180")
s.sendto(msg("CANCEL", 2), ("127.0.0.1", base))
d = recv("487")
tag = ";tag=" + d.split("To:")[1].split("tag=")[1].split("\r\n")[0] if "tag=" in d.split("To:")[1] else ""
s.sendto(msg("ACK", 2, to_tag=tag), ("127.0.0.1", base))
rtp = 0
t = time.time()
while time.time() < t + 2:
    try:
        r.recv(2048)
        rtp += 1
    except socket.timeout:
        pass
c = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
c.settimeout(2)
c.sendto(b'{"op": "status"}', ("127.0.0.1", ctl))
st = json.loads(c.recv(65536))
c.sendto(b"[1]", ("127.0.0.1", ctl))
bad = json.loads(c.recv(65536))
c.sendto(b'{"op": "status"}', ("127.0.0.1", ctl))
alive = json.loads(c.recv(65536))
out = [v for v in st["calls"].values() if v["dest"] == "5550199"]
print("state", out and out[0]["state"], "rtp", rtp, "bad", bad.get("ok"), "alive", alive.get("ok"))
P
fail=0
check() { # file, pattern, what
    grep -q "$2" "$D/$1" || { echo "FAIL: $3"; fail=1; }
}
check log "phone: INVITE from 5550100 for MS 1000002" "the line's call names its caller"
check log "phone: call 16776896 -> 1000002 on ch [1-3]" "1000002 is granted from PSTNI"
check st1 '"in1": {"state": "up"' "status: the call is up"
check st1 '"echo": true' "status: echo on"
check peer "in1: BYE to the site" "the line hangs up"
check peer "in1: BYE answered 200" "the site takes the line's BYE"
check log "phone: INVITE from anonymous for MS 1000001" "a call with no caller's number"
check peer "in2: CANCEL to the site" "the line gives up while it rings"
check peer "in2: refused 487" "the site ends the cancelled call: 487"
check st2 '"in2": {"state": "cancelled"' "status: the call cancelled"
check st3 '"dialed": "5550123"' "status: the number the MS dialed"
check bad '"ok": false' "an unknown request refused"
check parrot '"parrot": true' "parrot on"
check parrot '"parrot": false' "parrot off"
check sitecancel "state cancelled rtp 0 bad False alive True" \
    "the site's cancel: ended, no RTP; a request not an object refused, the peer up"
python3 - "$D/st1" <<'P' || { echo "FAIL: the echo: the site's audio counted and sent back"; fail=1; }
import json, sys
c = json.loads(open(sys.argv[1]).read())["calls"]["in1"]
sys.exit(0 if c["got"] > 50 and c["sent"] > 50 else 1)
P
[ $fail = 0 ] && echo "the phone peer's control: all passed" && exit 0
cat "$D/peer" "$D"/st* 2>/dev/null
grep "phone\|air MS" "$D/log" | head -60
exit 1

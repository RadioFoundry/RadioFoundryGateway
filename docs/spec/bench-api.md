# Bench API: one HTTP and WebSocket interface for SDR benches

How a host tool talks to a receive / transmit bench: an ESP32 board running the gateway (`esp_idf`), or the bench
daemon (the authors' own, which owns an RTL-SDR and an MMDVM modem on a Linux host; it isn't published, and every tool
here works against a board without it). Host tools speak it through the client `tools/bench/benchapi.py` (the HIL
tests in `hil-tests/` use it), so the same tool works against either bench. The board serves it (section 9). rdofradio and the
bench daemon don't: they speak the line protocol (section 14), which the board serves too. Section 10 maps v1 onto
the daemon.

Version 1. Section 11 says what works where; section 9 what the board has.

## 0. Goals and limits

- One interface for discovery, tuning, spectrum, I/Q, decoded DMR bursts, transmit and radio control.
- Control and snapshots are HTTP + JSON. Streams are WebSocket: JSON text frames for control and records, binary
  frames for samples.
- One sample clock (`sc`, section 2) ties bursts, I/Q, spectrum rows and transmit times together. Timing tests
  depend on it, and the board already schedules TX against its RX sample counter.
- The tools must keep working on a board with 8 HTTP sockets, about 7 MB of free PSRAM, USB Full Speed (the
  RTL-SDR at 288 kS/s at most) and Wi-Fi. So channel taps (48 kS/s) are the normal I/Q stream. The wideband
  stream is opt-in, and drops are reported, never hidden.
- Nothing transmits unless every gate in section 7 is open. A closed or silent socket stops a transmission.

## 1. Conventions

- Any request whose `Host` isn't the board's address, a local name or one in the settings' `web_hosts` is refused
  with 403 ([interfaces-http.md](fw/interfaces-http.md) §1).
- A POST, DELETE or WebSocket handshake that carries an `Origin` header that isn't the board's own host is refused
  with 403 (the board's server, [interfaces-http.md](fw/interfaces-http.md) §1); the tools send none.
- Base path `/api/bench/v1`. Frequencies are in Hz (`freq_hz`, floats), rates in samples/s, levels in dBFS, times
  in UTC seconds (`t`) or microseconds (`t_us`).
- Errors: HTTP status plus `{"error": "text", "code": "..."}`. On a WebSocket, a text frame
  `{"type": "error", "code", "error"}` is followed by a close. Codes and the tools' exit codes (the same as
  the bench daemon's client):

| code | HTTP | exit | Meaning |
|---|---|---|---|
| `bad_request` | 400 | 1 | malformed or missing parameter |
| `refused` | 403 | 77 | not allowed: frequency not listed, cap missing, TX gate closed |
| `busy` | 409 | 75 | held by another session; the body carries `queue` (`eta_s`, `worst_s`, `position`, `blockers`) |
| `timeout` | 504 | 75 | waited longer than `wait_max` |
| `no_signal` | 200 + `done.no_signal` | 3 | a trigger or burst wait ended with nothing heard |
| `unavailable` | 503 | 69 | the device (SDR, modem, radio) isn't working |
| `unsupported` | 404 / 501 | 69 | this bench can't do it |
| `internal` | 500 | 1 | anything else |

- Auth: none. Benches sit on a private test network, as the board's web UI does. TX still needs a lease and the
  gates in section 7.

## 2. The sample clock

`sc` is the count of wideband RX samples since the receiver started (u64), in the front end's own rate
(`info.sdr.rate`). Every stream says which run it belongs to (`run`, changed on a restart or retune) and how `sc`
maps to UTC:

```json
"clock": {"run": 7, "rate": 288000.0, "sc0": 0, "t0_us": 1792584000123456, "ppm": 0.42, "source": "ntp"}
```

`t_us = t0_us + (sc - sc0) * 1e6 / rate * (1 - ppm * 1e-6)` (the board learns `ppm` from its disciplined clock; it is
null until then: use 0). A channel tap's samples have their own index. Each I/Q frame carries the `sc` of its first
sample, rounded to a wideband sample, so a tool can line up a channel tap, a burst record and a TX time to one
wideband sample (3.5 us at 288 kS/s). `t0_us` is the time when the stream started; a board may steer its stream time after
that by microseconds (a W12 follows its hardware time marks, R3.57 of the LR2021 notes), and a burst's `t` follows. On the daemon, `sc` is the capture's sample index and `run` is the capture.

## 3. Discovery

`GET /info`: what the bench is, which changes only with settings.

```json
{"api": "v1", "device": {"kind": "esp32s3-gateway", "name": "...", "version": "0.3.0"},
 "sdr": {"frontend": "rtlsdr", "tuner": "R820T", "rate": 288000.0, "rates": [240000, 288000],
         "center_hz": 438147500.0, "gain_db": 29.7, "gains_db": [0, 0.9, ...], "ppm": 0.42,
         "window": {"lo_hz": 438032300.0, "hi_hz": 438262700.0}, "tx": false},
 "channels": [{"id": "SDR06", "name": "Operations 3", "freq_hz": 438162500.0, "cc": 2, "slot": 1,
               "caps": ["rx", "dmr", "nfm", "iq"], "in_band": true}],
 "radios": [{"name": "radio1", "kind": "odr", "caps": ["tune", "ptt", "mmdvm"], "port": "usb"}],
 "tx": {"freqs_hz": [], "bands_hz": [], "max_key_s": 0, "power": null, "max_dbm": null},
 "caps": {"spectrum": true, "bursts": true, "calls": false, "iq": ["cs16", "cf32", "cs8"],
          "iq_wideband": true, "tune": true, "tx": false, "radio_control": false},
 "limits": {"streams": 3, "iq_wideband_max": 1, "preroll_s": 0.4}}
```

Channel caps, as the bench daemon names them where they overlap: `rx` (in the receive window), `dmr` (a DMR demodulator
runs on it), `nfm` / `wfm` (FM demod available), `iq` (a channel tap can be opened), `mmdvm_tx` (the bench's modem
may transmit there), `station_tx` / `radio_tx` (a bench radio may key there), `sdr_tx` (the SDR front end may).

`GET /status`: what it is doing now. Load, drops and per-channel activity (`bursts`, `rssi`, `afc`, `idle`), the
sessions and leases, open streams, the TX state (`idle`, `armed`, `keyed`, with the lease) and the clock.

## 4. Sessions and leases

Several tools share a bench. A session holds leases on frequencies (as the daemon's `session` + `claim`) and, for an
exclusive retune or a transmitter, the device.

- `POST /session {"label": "hil-fm", "ttl_s": 30}` → `{"session": "s-3f2a", "ttl_s": 30}`. Every request with
  `X-Bench-Session: s-3f2a` renews it. It ends on `DELETE /session/s-3f2a`, at its TTL, or when its control
  WebSocket closes (`/session/s-3f2a/ws`: a client that keeps one open never has to renew).
- `POST /session/{id}/lease {"freq_hz": [...], "rx": true, "tx": false, "exclusive": false, "wait_max": 300}`
  returns a lease or `busy` with a queue position. A WebSocket form streams `queued` / `granted` the way the daemon
  does.
- `GET /session/{id}` renews the session and returns it:
  `{"session", "label", "ttl_s", "expires_in_s", "lease": null | {"freq_hz": [...], "rx", "tx", "exclusive"}}`.
  `DELETE /session/{id}/lease` drops the lease and keeps the session. Both `DELETE`s return `{"ok": true}`. An
  unknown or expired id is 404 `bad_request`.
- Receive needs no lease on a shared channel. A retune (section 5), a wideband stream when the bench limits them,
  and every TX need one.

## 5. Tuning

`GET /sdr`, and `PUT /sdr {"center_hz", "rate", "gain_db", "ppm"}` with an exclusive lease. A tune applies at run
time only: settings stay as they are, and the bench goes back to them when the lease ends. A tune increments
`clock.run` and sets the `retuned` flag on open streams. `"center_hz": "auto"` asks for the bench's channel plan.
The board refuses a rate above what USB Full Speed carries (`refused`, with the limit in the text).

On the board: `PUT /sdr?session=ID {"center_hz", "gain_db", "taps_hz"}`, after `POST /session/ID/lease
{"exclusive": true}` (one exclusive lease at a time; another gets `busy`). `center_hz` and `gain_db` take a number
or `"auto"` (the settings'); a fixed gain turns the AGC law off while it lasts. `taps_hz` lists up to 4
receiver channels at any frequency in the window (ids `T1`...): they decode like a configured channel (bursts,
calls, a channel's I/Q) but never go to MQTT or HBlink4. A center with no configured channel in the window gets one
tap of its own, an eighth of the rate above the center. Fields left out stay as they are. The rate is the
settings' and the ppm is learned, so those are refused. The receiver restarts at the new tune (about 0.3 s; the
reply comes once it runs) and `clock.run` increments. A stream bound to one channel ends with `done.why: "retuned"`;
all-channel and wideband streams go on, wideband I/Q frames with the `retuned` flag. A retune the board can't do
(a tap outside the window, too many channels) is refused and the tune before it stays. `GET /sdr` shows the retune
in force (`retune`, or null). `benchapi`'s `retune()` does this, and its `capture()` at a frequency with no
channel makes a tap for the capture and puts the settings back after it. The line protocol's `tune` (section 14.2)
is the same retune: while one is in force an exclusive lease is `busy`, and while an exclusive lease is held a
`tune` is.

## 6. Streams

All streams are WebSockets under the base path. Query parameters select. The first text frame is
`{"type": "start", ...}` with the clock, and the last is `{"type": "done", ...}` with counts. A frame with
`"type": "drop"` reports what the bench couldn't send (`samples`, `bursts`, `rows`) as it happens.

### 6.1 Spectrum

`GET /spectrum?since=SEQ` stays compatible with the board's current `/api/spectrum`: `{seq, bins, row_ms, rate,
center, rows}`, where each row is base64 with one byte per bin, value = -2 x dBFS, lowest frequency first.
`WS /spectrum/ws?bins=512&row_ms=200` pushes the same rows as binary frames: a 16-byte header (`RDSP`, u16 bins,
u16 row_ms, u64 sc), then the bytes. On the board, `sc` is the row's last sample, and the size is fixed (512 bins about
every 200 ms, as the start frame says, whatever the query asks); `seconds=` ends it, rows it fell behind on are a
`drop` frame with `rows`. Client: `Esp32Bench.spectrum_stream()`.

### 6.2 I/Q

`WS /iq?freq_hz=438162500&fmt=cs16&seconds=5&pre_s=0.3` gives a channel tap at 48 kS/s, centered on `freq_hz`
(any frequency in the window, not only a configured channel). `bw_hz` sets the tap filter. `rate=wide` gives the
front end's wideband samples instead (`fmt=cs8`, the RTL's own format; one such stream at a time). Other parameters:
`seconds` (or until close), `pre_s` (pre-roll from the bench's ring, up to `limits.preroll_s`) and
`trigger=level&threshold_db=10&min_ms=10&post_s=2`, which waits for the channel to rise above its own floor, as
the daemon's `capture-trigger` does. With a trigger, `seconds` is how long to wait: the stream is `pre_s` before the
rise, then `post_s` after it, or a `done` with `why: "no_signal"` if nothing rose. A trigger is on a channel tap,
not `rate=wide`.

Pre-roll frames come first, flagged 32 (pre-roll), with a `seq` of their own from 0; the live frames follow with
no gap between. The board keeps its history only while it is in use (a stream that reads it opened in the last 10
minutes), so the first stream after a quiet spell gets what it has, possibly none: count the flagged samples
(`benchapi` writes `preroll_samples`). A wideband stream, or a line protocol capture or trigger (section 14), keeps
only the wideband history warm; a channel's stream keeps the channels' histories warm only with `pre_s` or a
trigger. The channels' histories cost the DSP more.

Where the front end lost samples (its ring was full), the board puts zeros in their place so the samples keep real
time. A frame with such filler is flagged 1 (gap), and the done frame's `filled` counts it, in the stream's own
samples (a channel's share of the wideband filler); `benchapi` adds it to `gap_samples`.

cs8 and cu8 have the wideband 8-bit gain for a channel tap too: the front end's full scale is `scale_db` under
cs8's (42.14 dB on the LR2021, whose channel noise is about 1.4 of cs16's 32767: at the ADC's full scale cs8 was all
zeros; 0 on the RTL-SDR). The start and done frames give `scale_db` for every format (0 for cs16 and cf32): a level
in the samples less `scale_db` is dBFS.

Start frame:

```json
{"type": "start", "run": 7, "fmt": "cs16", "rate": 48000.0, "freq_hz": 438162500.0, "center_hz": 438162500.0,
 "scale": 32767, "sc_rate": 288000.0, "scale_db": 0.0, "gain_db": 29.7, "clock": {...}}
```

Binary frames: a 32-byte little-endian header, then `n` samples.

| Offset | Size | Field |
|---|---|---|
| 0 | 4 | `RDIQ` |
| 4 | 1 | version (1) |
| 5 | 1 | format: 1 cs8, 2 cu8, 3 cs16, 4 cf32 |
| 6 | 2 | flags: 1 gap (samples were lost before this frame), 2 clipped, 4 retuned, 8 tx active, 16 last, 32 pre-roll |
| 8 | 4 | seq (u32, per stream) |
| 12 | 4 | n (complex samples in this frame) |
| 16 | 8 | sc of the first sample (u64, wideband samples) |
| 24 | 8 | t_us of the first sample (i64) |

A client writes the samples in order, filling a gap with zeros so file position equals sample index
(`benchapi.iq_to_file` does this and writes `FILE.json`). The done frame carries `why` (`seconds`, `no_signal`,
`retuned`), `samples`, `gaps` (frames flagged gap), `filled` (filler samples, above), `scale_db`, `clip_pct`, and
for a trigger `trigger_sc`, `level_db`, `floor_db` (the channel's power when it fired and its floor before, in dB
full scale).

### 6.3 Bursts

`WS /bursts?channel=SDR06` (or `freq_hz=`; no selector for every channel) with optional `seconds`, `max_bursts`,
`until_end=1`, `soft=1` (adds `dibits`) and `fec=1`. Each frame is `{"type": "burst", "burst": {...}}`. Records use
The bench daemon's `dmr-bursts` field names:

| Field | |
|---|---|
| `t`, `sc` | UTC seconds and sample clock at the burst's sync center |
| `channel`, `freq_hz`, `slot` | where; `slot` from the CACH when there is one |
| `sync` | `BS_VOICE`, `BS_DATA`, `MS_VOICE`, `MS_DATA`, `TS1_*`, `TS2_*`, or `EMB` for voice B-F |
| `kind`, `dt`, `n` | `CSBK`, `VLC_HDR`, `VOICE_A`..`VOICE_F`, ...; data type; voice frame number |
| `cc` | color code from slot type or EMB |
| `cfo_hz`, `level_dbfs`, `dev_hz`, `sym_err` | demodulator measurements |
| `grid_err_ms` | offset from the 30 ms TDMA grid of this run |
| `pi`, `lcss` | voice B-F's EMB; `null` otherwise |
| `fec` | what each code corrected: `slot_type_corrected`, `bptc_ok` and `bptc_corrected` (of 196 bits), `rs129_ok` (voice LC), `crc_ok` (CSBK, data and PI headers); voice: `emb_corrected` (B-F), `ambe_corrected` (each frame's Golay data bits), `ambe_bad` (a frame past 3); then `bit_err_est` (their sum, a floor) and `fec_ok` |
| `lc` | decoded link control when the burst completes one, else `null`: the voice LC on headers and terminators, voice E's embedded LC (with `emb_flco`), a CSBK's `csbko`, `fid`, `crc_ok`, `src`, `dst`. An LC has `type` (`grp_voice`, `priv_voice`, `talker_alias_hdr`, `talker_alias_blk1`-`3`, `gps_info`), `flco`, `fid`, `raw`, and by type `src`, `dst`, `group`, `so` and its flags, `lat`/`lon`, or the alias `format`/`length` |
| `raw_hex` | the 33-byte burst |

### 6.4 Calls

`WS /calls?channel=` sends one record per call (start, end, src, dst, slot, encrypted, burst count, lost) and,
with `audio=ambe`, the AMBE frames. Not built: `audio=pcm` (the board doesn't decode voice). On the board, records come from the
SDR's trackers: `{"type": "call", "event": "start" | "late_entry" | "end" | "lost", "channel", "freq_hz", "t",
"slot", "src", "dst", "group", "cc"}`, an end also with `start`, `duration`, `ber`, `rssi`, `voice_bursts` and `lost`;
the trackers' other events (CSBKs, data) as `{"type": "event", "event", "dmr": {...}}`; with `audio=ambe`, `{"type":
"ambe", "channel", "slot", "n", "t", "frames": [three 72-bit frames as hex]}` a voice burst. Encryption isn't marked
yet. Client: `Esp32Bench.calls()`.

## 7. Transmit

`WS /tx?session=s-3f2a&lease=L&freq_hz=438487500&via=sdr|modem|radio:NAME`. Gates, all of which must be open, or
the socket closes with `refused`:

1. The bench was built with TX (`CONFIG_RDOF_BENCH_TX` on the board) and its front end can transmit (`info.sdr.tx`).
2. `freq_hz` is in the bench's TX list (`info.tx.freqs_hz`) or one of its bands (`info.tx.bands_hz`, low and high
   Hz), which only the settings file or the daemon's config changes, never this API.
3. The session holds a lease on it with `tx: true`. A lease has no `allow_rf` default: the client asks for it.
4. Key time per transmission ≤ `info.tx.max_key_s`, power ≤ `info.tx.max_dbm` (dBm at the antenna), or without it
   `info.tx.power` (an RF level on the transmitter's range, −1 when `max_dbm` is set). The bench clamps; lowest by
   default.
5. Optional: a hardware arm input (a GPIO jumper on the board) must be closed.

Client frames:

- `{"type": "bursts", "items": [{"raw_hex": "...", "slot": 1, "at_sc": 123456789}, ...]}`: DMR bursts, each
  scheduled at a sample-clock time, or back to back on the TDMA grid when `at_sc` is left out. Through the modem
  or a radio, `at_sc` can't be honored (`timed: false` in the ack).
- `{"type": "iq", ...}` followed by `RDIQ` binary frames: samples to the SDR front end at `info.sdr.tx_rate`.
- `{"type": "fm", "tone_hz": 1000, "ctcss_hz": 100, "seconds": 2}`: a test tone, built by the bench.
- `{"type": "unkey"}`: stop now and drop what's queued (an abort; sent before the keying starts, nothing goes out).
  A transmission ends by itself once its queue is on the air (`unkeyed` `end`), so a client doesn't send `unkey`
  after its last burst.

The bench answers `{"type": "ack", "queued_s", "timed"}`, then `keyed` (with `sc`), `unkeyed`, and `underrun` if the
queue ran dry mid-transmission. Dead-man rule: TX stops when the socket closes, when no frame or ping arrives for
2 s, when the key time runs out, or when the lease ends. Every keying is logged with the session label, frequency,
start, length and peak power, in `/status` and in the bench's log.

On the board (`bench_tx.c`, the job in `common/src/benchtx.c`, host-tested in `host-tests/test_benchtx.c`):

- `via=modem` is the board's SDR modem (sdrmodem), when its front end can transmit (not an RTL-SDR). A bench job
  comes first: when a roamer has the modem, the job takes it as `outbound` does (the roamer's modem parked, a call it
  was sending cut, given back after), and its bursts go out as built. (It used to go through the router's
  transmitter pool, whose transceiver could refuse the stream and framed the call itself; it doesn't now, and
  `info.tx.router` is false.) The transmitter sends at the job's power (`--power-dbm`, or the older `--power`
  0-255), under `bench.tx`'s `max_dbm` (or `rf_level`) at most: a modem's tune lowered to it on the modem's `tx` map
  (its least under a cap without one). `via=radio:NAME` is a bench radio with `"proto": "mmdvm"`, through its link's guard (lowest power, TX
  data only on the frequency), and not while it's linked. `via=sdr` (I/Q, `fm`) is `unsupported`. Both paths drive
  an MMDVM modem in simplex: `SET_CONFIG`, `SET_FREQ` (RX = TX), `SET_MODE` DMR, one `DMR_DATA2` a burst, paced at
  60 ms a burst, three ahead of air time, held back while the modem's queue is nearly full. A burst's control byte
  comes from its sync (voice sync, data sync with its slot type's data type) or, for voice B-F, from `n`, its EMB
  (LCSS: first B, last E, single F; continuation C, or D after C) or its place after the last voice sync. So a late
  entry may start at B-F with no voice sync before it (one starting at D is taken as C unless `n` says so); a B-F
  after F with no A between is refused.
- What may go out is `bench.tx` in the settings: `{"freqs_hz": [whole Hz, up to 8], "bands_hz": [[low, high] in
  whole Hz, up to 8], "max_key_s": 10 (60 at most),
  "max_dbm": -20 (dBm at the antenna) or "rf_level": 0 (an RF level, 0-255, on the transmitter's range), "arm_gpio":
  -1}`. Without it nothing transmits. `arm_gpio` is a
  jumper to ground, read with the pull-up on; pulling it stops a keying.
- One job at a time: a second socket is refused at the handshake. A gate that's closed (or a bad query) is an
  `error` frame and `done` once the socket is up, with the codes of section 1.
- Frames: after `start`, `ready` (the modem answered), `ack` (`bursts`, `queued`, `queued_s`, `timed: false`),
  `keyed` (`t`, UTC), `unkeyed` (`why`: `end` (a terminator), `unkey`, `underrun`, `max_key`, `deadman`, `stopped`,
  `refused`; `seconds`, `bursts`), `underrun`, `error`, and `done` (`bursts`, `keyings`, `underruns`). A bursts
  frame that would run past `max_key_s` is refused whole, and the job stops; a client streaming a longer call has
  already keyed by then, so it checks the whole call against `info.tx.max_key_s` before it opens the job. A key-up
  that reaches `max_key_s` anyway ends the job (`unkeyed` `max_key`, then `error` `refused`): it never keys again with
  part of the call missing. A ping is either a WebSocket ping or `{"type": "ping"}`.
- `info.tx`: the policy, `arm` (its GPIO and whether it's in), `built`, `via` (the paths, `modem` when the front end
  can transmit, `radio:NAME` for each MMDVM radio), `modem` ("ready" or why not). `caps.tx` is true when the
  settings allow some TX. `status.tx`: `state` (`idle`, `setup`, `armed`, `keyed`), the open `job`, and `log`, the
  last eight keyings.

The client is `benchapi.TxStream` (`Esp32Bench.tx()`; it pings every half second and keeps about 1.5 s queued).
Tested on air 2026-10-21 through a DM32 on RadioFoundry (its MMDVM hotspot over an FTDI cable, `via=radio:dm32`,
lowest power): a radio check, a 2 s call (silence with its embedded LC), a text message, both refusals, and a client
frozen mid-call (stopped by the underrun 1.8 s later, before the 2 s dead-man).

## 8. Radios

A bench radio is a radio wired to the bench: a RadioFoundry radio on USB, or an MMDVM modem or hotspot. The daemon calls these
stations.

- `GET /radios`, `GET /radios/{name}`: model, firmware, port, the channel it's on, held by.
- `POST /radios/{name}/tune?session=ID {"freq_hz", "mode": "dmr|fm", "cc", "slot", "tg", "private"}` needs a
  lease on that frequency (receive is enough: a tune doesn't key). Only a RadioFoundry radio is tuned this way, over
  its debug link; `&proto=odr-debug` for a RadioFoundry radio set up as `mmdvm`. An MMDVM modem is tuned by each
  transmit job.
  The bench leaves hotspot mode, turns the VFO on, sets the frequency, then mode, color code and slot (for DMR),
  and the call target when `tg` is given. It answers once the guard has checked the radio at the new frequency:
  `{"radio", "freq_hz", "mode", "rx_hz", "power"}` (power forced to the lowest step). Fields left out stay as they
  are. Refused (409 `busy`) while the radio is linked or transmitting; 503 `unavailable` when the radio refuses a
  step or ends up elsewhere.
- `WS /radios/{name}/link?proto=odr-debug|mmdvm`: the radio's serial port, raw, behind a guard. The guard parses the
  protocol (RadioFoundry debug link: `A5 5A` frames, CRC-16/CCITT-FALSE; MMDVM: `E0` frames). It drops a write that would key
  on a frequency the lease doesn't cover or raise power, and forces the lowest power. This is the daemon's station
  bridge, over a WebSocket.
- Burst TX through a radio is section 7 with `via=radio:NAME`.

Where a radio is attached comes from the bench's config. On the board each is a device in the settings (a `radio`
speaks `odr-debug`, a `modem` speaks `mmdvm`), named in `bench.devices` (fw/config-v3.md §4.6):

```json
{"name": "rf1", "kind": "radio", "port": {"uart": 1, "tx": 17, "rx": 18, "baud": 921600}}
{"name": "hs1", "kind": "modem", "port": {"usb": "cdc-acm", "vid": "0483", "pid": "5740"}, "hears": false, "transmits": false}
{"name": "rf2", "kind": "radio", "port": {"usb": "uart", "serial": "FT1A2B3C", "baud": 921600}}
```

- `uart`: one of the MCU's UARTs, with its pins (and optional `rts` / `cts`).
- `usb`: a device on the OTG host port, alone or behind a hub next to the RTL-SDR: `cdc-acm` (`vid` and `pid`
  required, so it can't take the RTL-SDR), or `uart` for the common USB-serial bridges (FTDI, CP210x, CH34x; `vid`
  / `pid` optional). The first matching device is opened; `serial` and `usb_port` are accepted for telling two
  identical devices apart, but the firmware doesn't use them yet. A radio that isn't there is `unavailable`, and
  comes back when it's plugged in.

On the link, binary frames are the radio's serial bytes both ways. Text frames from the bench are the guard's
events: `{"type": "guard", "event": "refused" | "tx_violation" | "power_step" | "aprs_power_lowered" |
"check_failed", "detail"}`. `?session=ID` takes the TX frequencies from that session's lease (a lease with
`"tx": true` and its `freq_hz`); without one the link is receive only. For a RadioFoundry radio the guard checks the radio
(power to the lowest) as the link opens. The link follows its session's lease: when the TX frequencies change the
radio is checked again, and when the session ends the link becomes receive only (a RadioFoundry radio's transmission found then is
a violation and is released). When the tool's socket closes, the guard unkeys the radio (RadioFoundry: PTT release; MMDVM:
the modem to idle). On MMDVM, `SET_FREQ` goes to the radio with its power byte at 0, and TX
data is refused (a NAK) until a `SET_FREQ` names a declared TX frequency.

## 9. The board's side

| File | What |
|---|---|
| `esp_idf/main/bench_api.c` | info, status, sdr, spectrum, sessions and leases, `GET /radios`; the bursts and I/Q WebSockets, each sent from a task of its own on core 0 |
| `esp_idf/main/bench_radio.c` | the radios (section 8): their ports (MCU UART; USB CDC-ACM; FTDI, CP210x and CH34x through Espressif's drivers) and `WS /radios/{name}/link` |
| `common/src/benchguard.c` | the link's guard, the bench daemon's as a state machine (host tests in `host-tests/test_guard.c`) |
| `esp_idf/main/bench_tx.c` | `WS /tx` (section 7): opens the path, runs the job from a task of its own, checks the lease and the arm jumper, keeps the keying log |
| `common/src/benchtx.c` | the transmit job: gates, queue, pacing, key time, dead-man rule (host tests in `host-tests/test_benchtx.c`) |
| `common/src/benchcfg.c` | `bench.devices` and `bench.tx` from the settings |

How it hooks in:

- `sdr_task.c`: the receiver's burst hook is `bench_on_burst` (it calls the SDR transceiver's `sdr_tx_heard`, then
  queues a copy while a bursts stream is open), and `bench_on_chunk` runs after each DSP chunk (channel taps and
  the wideband samples, copied only while an I/Q stream is open). A full queue or ring is a `drop` frame or a `gap`
  flag; the DSP never waits on a socket.
- `web.c`: `bench_api_register(server)`, 48 URI handlers, and a URI match that takes a `*` for one path segment.
  `CONFIG_HTTPD_WS_SUPPORT=y` in the sdkconfig defaults.
- The I/Q ring is 768 kB of PSRAM (about 1.3 s of the wideband stream). One wideband stream at a time.
- The bench API's buffers, queues and task stacks are in PSRAM (`EXT_RAM_BSS_ATTR`,
  `CONFIG_SPIRAM_ALLOW_BSS_SEG_EXTERNAL_MEMORY`): in internal RAM they left the DSP without its buffers.
- Measured on the N16R8 (2026-10-21, 5 channels at 288 kS/s, DSP load 0.76 at rest): a cs16 channel tap raises it to
  about 0.88 with no drops. The wideband stream takes it to 0.96 (cu8, cs8) or 1.0 (cs16), and the receiver loses
  chunks (`dropped_chunks` in status) while it runs. The stream itself has no gaps. The cost grows with the bytes
  sent, not the conversion, so it is most likely PSRAM cache contention between the network path on core 0 and the
  DSP. Don't stream wideband while the decoder's output matters.

- Kconfig: `CONFIG_RDOF_BENCH` (the API; off, the hooks are the receiver's own) and `CONFIG_RDOF_BENCH_TX` (`WS /tx`).
- Query values are percent-decoded.

- Pre-roll: `bench_on_chunk` keeps 2 s of every channel (cs16) and of the wideband samples (cs8) in PSRAM rings,
  about 4.5 MB with five channels, and skips the channels' ring if that would leave less than 1.5 MB free. Writing
  them costs about 0.11 of a core (`history_load` in the v1 status; the wideband ring alone 0.04 on a W12), so it
  runs only within 10 minutes of a stream that reads it being opened. The rings hold PSRAM only then: the channels'
  only while a channel stream with pre-roll or a trigger keeps them warm, the wideband one while a capture or a wide
  stream does; cold, both are freed. (Kept for good, the channels' 2.7 MB on a W12 left a channel tap no room for its
  ring, and an rx cut its channel from the history in software instead, with gaps.)
  The wideband ring rounds as the streams do, so a wide cs8 or cu8 stream's frames go from the DSP as references to
  the ring, and the stream task copies the bytes in
  (`stream_load`: the DSP's share for the I/Q streams' frames). A reference the ring has moved past (the stream more
  than 1.8 s behind) is dropped: the client sees the samples missing. A stream past its `seconds` ends 2 s after its
  last frame (or 20 s late), not while frames still come. A stream's pre-roll goes out from the stream task, read from the rings; it doesn't hold up
  the DSP. The level trigger is measured in `bench_on_chunk` on each chunk of the channel's output.

I/Q at a frequency that isn't a configured channel's needs a tap (`PUT /sdr`, section 5); `benchapi`'s
`capture()` makes one.
A WebSocket the board can't
serve (no such channel or radio, all streams in use, the radio already linked) is refused at the handshake
rather than with an error frame; the log says why.

## 10. The bench daemon

The mapping, for an adapter (a small HTTP/WS server on the bench host that talks to the daemon's socket; none is
built):

| v1 | Bench daemon |
|---|---|
| `GET /info` | `info` (window → `sdr`, channels and caps as they are, stations → `radios`) |
| `GET /status` | `status`, `activity` |
| `POST /session`, lease | `session` (connection-scoped) + `claim` / `release` |
| `PUT /sdr` | an exclusive `capture` with its own center and gain (the daemon has no standing retune) |
| `WS /iq` | `capture` (cs8 to a file, at 1.536 MS/s) or `trigger` (a channelized cf32 / cs16 file); the adapter streams the file |
| `WS /bursts` | `bursts` (`dmr-bursts` records), else `listen` |
| `WS /spectrum/ws` | none: it would need an FFT over the shared receiver's samples |
| `WS /tx via=modem` | `run --modem` with a burst file; `timed: false` |
| `WS /radios/{n}/link` | `bridge` (the station guard) |

`benchapi.DaemonBench` does the read side of this mapping on the client (info, status, bursts, capture), over
ssh with a small relay that keeps stdin open for the request's lifetime, because the daemon cancels a request on EOF.

## 11. What works where

| Operation | Board, legacy endpoints | Board, v1 | Bench daemon via `benchapi` |
|---|---|---|---|
| info, status | yes (`/api/status`, `/api/resolved`) | yes | yes |
| spectrum | yes (`/api/spectrum`) | yes | no (`unsupported`) |
| bursts | over MQTT (`{root}/{channel}/{app}/raw`), credentials from the environment, no `sc` / level / cfo | yes | yes |
| I/Q capture | no | channel taps (cs16, cf32, cs8, cu8) and the wideband stream (cs8, cu8, cs16); pre-roll up to 1 s; level trigger on a channel | yes (cs8 file, fetched and removed) |
| tune | no | `PUT /sdr`: center, gain and taps, under an exclusive lease | through an exclusive capture |
| TX | no | DMR bursts through the SDR modem (a front end that transmits) or an MMDVM bench radio; no I/Q or FM (the line protocol's signal modes are in 14.6) | modem jobs (`run`), not through `benchapi` |
| radios | no | list, the guarded link (`benchapi.link_pty` puts it on a pty), and tune for a RadioFoundry radio | `bridge`, not through `benchapi` |

The MQTT fallback has one catch: several receivers publish the same channel ids under the same root, so a burst on
`DMR/SDR06/sdr/raw` may come from another receiver. Point the board at its own root or app name while testing.

## 12. Decided

- No auth (private test network).
- Radios on a board UART (number and pins in the config) or on the USB host port (CDC-ACM or a USB-serial
  bridge, directly or behind a hub). Section 8.
- The gateway takes the daemon's place: the board serves v1 and the line protocol, rdofradio the line protocol
  (section 14), and `tools/bench/rfgbench.py` replaces the daemon's client. The daemon doesn't speak v1.
- v1's TX path is DMR bursts through the board's MMDVM modem emulation (sdrmodem), on a front end that transmits,
  or an MMDVM bench radio (section 7).
- Burst analysis and the bench helpers are this project's own code (`tools/bench/`); nothing imports the daemon's
  package.

## 13. Open questions

1. MQTT login for the fallback: from `RDOF_BENCH_MQTT_USER` / `RDOF_BENCH_MQTT_PASSWORD` only. The board's
   `/api/config` has it, but tools must not scrape credentials. The v1 bursts stream removes the need.
2. Wi-Fi throughput with three cs16 taps and the spectrum push, while MQTT and HBlink run: measure before fixing
   the defaults.

## 14. The line protocol (TCP)

The bench daemon's own protocol, served by the gateway over TCP, so that a tool written for the daemon's client works
against a board or rdofradio with a client of this project in place of the daemon's: `tools/bench/rfgbench.py`, with
the daemon client's subcommands, options, output and exit codes (section 14.5). It sits beside v1 (sections 3-8) and
shares its parts: the sessions, the burst feed, the I/Q history and the transmit job.

### 14.1 Framing

- TCP, port 7373 by default: `CONFIG_RDOF_BENCH_LINE_PORT` on the board (0: off), `--bench [ADDR:]PORT` on rdofradio.
- Found by DNS-SD: a gateway lists the line as `_rfgbench._tcp` (instance: its info's device name), TXT `kind`
  (`esp32s3-gateway`, `rdofradio`), `ver` and, on a board, `mac` (the Wi-Fi station's).
- One request a connection: a JSON object on one line. The replies are JSON objects, one a line. A reply line with
  `"bytes": N` is followed by N bytes of payload (I/Q samples) before the next line.
- Closing the connection cancels the request: a capture stops, a transmission unkeys, a session ends. A `run`,
  `bursts`, `listen`, `capture` or `measure` can instead be ended now with what its timer's end gives: `{"op": "end"}`
  on its own connection, or (`run`) `stop` from another (section 14.3).
- Errors are `{"error": "text", "code": "..."}`, the request's last line, with the codes of section 1 plus the
  daemon's `deadlock`. A wait is reported as the daemon's: `{"state": "queued", "kind", "eta_s", "worst_s",
  "ahead", "blockers"}`, then `{"state": "granted", "kind", "waited_s"}`. `{"note": "text"}` is for the user.
- At most 8 connections at a time on a board, 32 on rdofradio; one more is answered with `busy` and closed.

### 14.2 Ops

Field names are the daemon's (frequencies in MHz, unlike v1).

| op | request | replies |
|---|---|---|
| `info` | | `window` (`enabled`, `lo`, `hi`, `center` MHz, `fs`, `gain`, `dc_guard_khz`, `ppm`, `ppm_source`, `ppm_tol`, `ppm_ref`, `lo_ppm`, `fs_ppm` (section 14.7), `tx_lo`, `tx_hi` MHz: where the transmitter tunes now, each platform's own limit (a W12: 1 MHz either side of `center`, the LR2021's one synthesizer; rdofradio in full duplex: the modulator's reach around its TX LO); both 0: anywhere it can), `tune` (null, or `session`, `label`, `for` `"session"` or `"request"`, `state` `"tuning"` or `"tuned"`), `sdr` (`"shared"` when the receiver runs), `channels` (one per receiver channel and TX frequency: `freq`, `ch`, `in_window`, `listed`, `caps`, `claimed_by`, `keyed`, `rx_port`: the receive port it hears on, `null` for a TX frequency no channel hears), `port_mode`, `ports_max` and `ports` (section 14.11), `tx` (null, or the transmit limits as the WebSocket info's: `max_key_s`, the longest key-up; `max_dbm`, dBm at the antenna, null with none; `power`, the highest RF level 0-255, null when `max_dbm` caps it instead; a job with a longer key-up is refused before `started`: an `outbound` by its `seconds`, the others by their bursts at 60 ms each plus the lead, each of `calls` a key-up of its own), `tx_bands` (`[low, high]` MHz each: where else it may transmit, `bench.tx.bands_hz` or rdofradio's `--bench-tx LOW-HIGH`; a frequency in one is a transmit frequency as a listed one with `tx` is), `stations` (`modem`: the gateway's own modem, `kind` `sdrmodem`, or `mmdvm` with the modem's description in `model` and `mmdvm_tx` in place of `sdr_tx` in the channels' caps; `tx`, `held_by`, `waiting`), `modem` (`held_by`, `waiting`, `next_job_eta`), `default_caps`, `device` (kind, name, version), `rx_ports` (the front end's receive ports a raw capture can take, 1 or 2: `rx_port`, below), `tx_ports` (the transmitter's ports a job's `tx_port` can pick, 1 or 2: section 14.11), `signal_modes` (section 14.6), `repeater_modes` (`bench_repeater`'s `mode`s: `["dmr"]`, with `"p25"` and `"nxdn"` on a duplex MMDVM modem; `[]` with no repeater; `stations[0].modes` the same), `jobs` (`bench_tx`, `bench_repeater`, `outbound`, `mssim`, `signal_tx`, `ipgw`, `site`: null when this bench can run it, else the reason it can't, section 14.9) |
| `status` | | `sdr`, `receiver` (`seconds`, `overflows`, `clip_pct`, `dsp_skipped`, `decode_dropped`, `captures`), `transmitter` (below), `held`, `waiting`, `sessions`, `tx` (section 7's) |
| `session` | `label`, `expect_s`, `max_s` | `{"session": ID, "label"}`, then nothing until the connection closes (the session ends with it) or the session's `max_s` runs out (`{"ended": "max_s"}`) |
| `claim` | `session`, `freqs`, `caps`, `wait_max` | queued / granted, `{"claimed": [MHz], "window"}` |
| `release` | `session`, `freqs` (none: all), `hold`, `tune` | `{"released": [MHz], "hold", "tune"}` |
| `tune` | `session`, `center` (MHz or `"auto"`), `gain` (dB or `"auto"`), `taps` ([MHz]), `ports` (`[1]` or `[1, 2]`, section 14.11) | `{"tuned": {"session", "window", "channels": [{"freq", "ch", "id"}]}}` once the receiver runs at it |
| `hold` | `session`, `expect_s`, `max_s`, `wait_max` | queued / granted, `{"held": ID}`: the modem is the session's until `release --hold ID` or the session ends |
| `run` | `session`, `job` (section 14.3), `argv`, `kind`, `expect_s`, `max_s`, `wait_max` | queued / granted, `{"started": ID}`, `{"out": line}` and `{"err": line}`, `{"tx_fault": ...}` (a job that took the transmitter, below), `{"exit": code}` |
| `bursts` | `session`, `freq`, `seconds`, `max_bursts`, `until_end`, `cc`, `soft` | `{"ready": t0}`, `{"burst": record}`, `{"done": summary}`, or `no_signal` |
| `listen` | `freq`, `seconds` | `{"burst": record}` |
| `stop` | `job` (a `run`'s `started` ID), `session` (the job's, when it has one) | `{"stopped": ID}`; `bad_request` when no such job runs, `refused` for another session's job or an `outbound` |
| `capture` | `session`, `freq`, `seconds`, `pre_s`, `gain`, `mode`, `offset_khz`; with `raw`: `rate`, `rx_port` | `{"ready": t0, "shared": true, "center": MHz, "pre_s", "fs", "sc0"}` (sc0: the first sample's, so a client places every frame, gaps as zeros), `{"iq": {"seq", "n", "sc", "flags"}, "bytes": N}` + cs8 samples, `{"done": meta}` |
| `trigger` | `session`, `freq`, `bw`, `pre_s`, `post_s`, `threshold_db`, `min_ms`, `timeout_s`, `fmt`, `until_end`, `max_s`, `floor_db`, `floor_s` | `{"armed": {"floor_db", "rate"}}`, `{"iq": ...}` + samples (`sc` the channel sample's index), `{"done": meta}`, or `no_signal` |
| `track` | `session`, `freq`, `mode` (`fm`, `4fsk`), `bw`, `interval_ms`, `line_ms`, `threshold_db`, `min_ms`, `timeout_s`, `max_s`, `post_s`, `drift_s`, `floor_db`, `floor_s` | `{"armed": {"floor_db", "rate"}}`, `{"track": line}` an interval, `{"done": summary}`, or `no_signal` (section 14.8) |
| `activity`, `burstlog`, `bridge` | | `unsupported` |
| `mssim` | `session`, `action` (`arm`, `disarm`, `status`), arm: `freq`, `cc`, `power`, `seconds` (300, at most 1800) and the profile's fields; `since` | `{"mssim": {"armed", "arming", "answered", "ended", "log": [entry], "next"}}` (arm: `{"mssim": {"armed": true, "freq", "cc", "note"}}`) |
| `ipgw` | `session`, `action` (`arm`, `disarm`, `status`: the default), arm: `freq`, `cc` (1), `power_dbm` or `power`, `seconds` (300, at most 1800), `id` (0), `mode` (`listen`, `routed`); listen: `listen` (0: any free port), `to` (`"a.b.c.d"` or `"a.b.c.d:port"`; the client's address); routed: `hosts` (`["a.b.c.d/n"]`; the bench's subnet) | arm: `{"ipgw": {"armed": true, "listen", "id", "freq", "cc", "to", "seconds"}}` (routed: `"mode": "routed"`, `radio_net`, `hosts` in place of `listen`, `to`); status and disarm: `{"ipgw": {"armed", "session", "mode", "freq", "cc", "id", "listen", "to" (routed: "lan", "listen" 0, "hosts"), "left_s", "up_packets", "down_packets", "down_inbound", "routed_down", "flows", "heard", "tx", "counters"}}` (none armed: `{"ipgw": {"armed": false}}`); section 14.10 |
| `site` | `action` (`start`, `status`: the default, `air`, `stop`); start: `kind` (`t3`), `carriers`, `cc`, `seconds`, `air_ms`, `air_id`, `air_tg`, `air_ambe_hex`, `tier3`, `network`; air: `line` | start: `{"site": {"starting": true, "seconds", "carriers", "air_ms", "restart_s"}}`; status: `{"site": {"running", "kind", "left_s", "carriers", "air": [MS]}}` (none: `{"site": {"running": false, "last"}}`); air: `{"site": {"sent": true}}`; stop: `{"site": {"stopping": true, "restart_s"}}`; section 14.13 |
| `measure` | `plan` (section 14.12) | `{"ready": t, "measure": true}`, `{"capture": ...}` as each capture starts, `{"hop": ...}` a sweep's hops, `{"record": ...}` a step, with `keep_iq` `{"iq": ...}` + int16 samples, `{"done": summary}` |

- `mssim` is a timed confirmed-data responder (rdofradio and a board with an SDR modem; `rdof/mssim.h`): it plays a radio that answers
  confirmed data packets N slots after they end, for testing the far end's retries and turnaround. `arm` takes the
  transmitter as a transmit job does (a transmit frequency with a receiver channel on it, the transceiver paused or a
  duplex repeater stopped and its modem simplex; on an MMDVM modem its timing is the serial port's and a key-up's, learned from what's heard back) and holds it until `disarm`, `seconds` or the profile's `count`. The profile: `answers` (1-8
  steps, packet k gets step k, the last one after, or k mod n with `"repeat": true`), each `answer` (`ack`, `nack`,
  `sack`, `none`, `ack2`: an ACK and the same burst 60 ms later), `slots` (1-200: the answer's first burst starts
  this many 30 ms slots after the end burst's start), `nack_type` (1), `sack_type` (0), `resend` (SACK: the block
  numbers asked for again); one step may be given flat. `end`: `block` (the last block), `terminator` (the
  terminator after it; where one was expected when none came) or `learn` (a terminator when the sender's previous
  packet had one). `to`, `from`: answer packets between these IDs only. Answers are to individual confirmed packets
  (DPF 3, A=1); the response header swaps the IDs and keeps the SAP and N(S); the sync is MS, or in TDMA direct mode
  the other timeslot's when `slots` is odd; `sync` (`ms`, `bs`, `ts1`, `ts2`; `auto` the default) forces one (no
  CACH with `bs`). A log `entry` per packet: `seq`, `src`, `dst`, `sap`, `ns`, `fsn`, `blocks`, `heard`, `dbsn`
  (hex: serial numbers with good CRC-9s), `rate_dt`, `terminator`, `end`, `end_heard`, `step`, `family` (the
  packet's sync), `sync` (the answer's), `answer`, `slots`, the positions `header48`, `end48`, `asked48`,
  `placed48`, `air48` (48 kS/s receiver samples; -1 none), `sent`, `failed`, then `turnaround_us` (start to start)
  and `gap_us` (from the end burst's 27.5 ms) when sent, and `air_turnaround_us`, `air_gap_us`, `air_late_us` where
  the answer was heard back. `status` gives the entries after `since`, as many as fit; `next` is the `since` for the
  next read. `rfgbench.py mssim arm|disarm|status|watch`.
  An `arm` where no channel decodes DMR (or past the transmitter's reach) tunes the receiver there first, as `trigger`
  does; that tune is held while the responder is armed (until `disarm` or its `seconds`, or its session's end), and
  other requests outside it are `busy` meanwhile.
- `tune` moves the receiver's window for the session, as `PUT /sdr` under an exclusive lease (section 5; the same
  code on a board): fields left out stay as they are, `"auto"` is the settings', `taps` (up to 4 on a board) are
  receiver channels at any frequency in the window (ids `T1`...) that decode like configured ones, `[]` drops them.
  A center with no channel in the window gets a tap an eighth of the rate above it. The reply comes once the
  receiver runs at the new tune (about 0.3 s); a tune the bench can't do is `refused` (or `bad_request`) and the
  one before it stays. The window is the session's until `release` with `"tune": true` (or a release of
  everything) or the session ends, its connection dropped included: then the settings again. Meanwhile another
  session's `tune` is `busy`, and so is its request for a frequency outside the window (`bursts`, `listen`,
  `capture`, `trigger`, `rx`); one inside the window runs. On a board an HTTP exclusive lease makes `tune` `busy`
  and the reverse. A tune or its end ends the streams cut from the window (`bursts` and `listen` with `done.reason`
  `"retuned"`, `capture`, `trigger` and `rx` with `busy`). A request that comes while a tune or its end is being
  applied waits for it and then runs (or is `busy` if the tune it finds is another session's).
- rdofradio's tune points channels at the taps (each on a channel the site's repeater or transceiver isn't using, from
  the last one down; one of theirs when none is spare) and moves the RX LO only when the taps don't fit the window
  as it is (within 0.4 of the rate of the center, 25 kHz clear of the DC): a Pluto's 19.872 MS/s window holds a whole
  plan, so a job inside it costs the site one channel. The LO goes where asked when the taps fit there, else an
  eighth of the rate under the first tap. While it's moved, the other channels hear nothing (their bursts dropped)
  and `freqs` lists only the taps. A tap's bursts go to the bench, the modem and the responder, never to the network.
  The I/Q history (or, with the FPGA channelizer, the channels' history) starts again where the LO moved. A `gain`
  sets the SDR's receive gain (`--gain` is the settings'). The settings come back with the untune.
- `trigger`, `rx`, `capture` and `bursts` at a frequency outside the window (for `bursts`, any frequency no
  channel decodes DMR on), with or without a session, tune for themselves when nobody holds the window and no other
  request is using it: `{"note": "tuning the receiver to F MHz for this request"}`, the center an eighth of the rate
  under the frequency (clear of the DC) with a tap on it (a board's tap decodes DMR), then the op as usual; the
  settings come back when the request ends. `"tune": false` refuses instead; while another request uses the window,
  or another session holds the tune, it is `busy`. One exception: a request with no session, at a frequency in the
  window, while another such request's own tune holds it, adds its tap to that tune (`{"note": "tuning the receiver
  to F MHz for this request (a tap more on another request's tune, the center as it is)"}`). The taps already there
  stay on their channels, so the requests on them hear on; the tune lasts until the last request on it ends. With
  no channel left for the tap it is `busy`.
- So do transmit jobs (`run`'s bench_tx jobs, `outbound`, `tx`) on a frequency past the transmitter's reach around
  the center (`tx_lo_hz`-`tx_hi_hz` in the window, `tx_fs` its stream's rate, `tx_reach_hz` how far from its LO it
  sends a span of carriers: a W12 transmits within 1 MHz of where it receives), and a `run` job that hears (`listen`, `listen_after`) where no channel decodes DMR: the receiver tuned there for the job, back
  after it. A frequency `bench.tx` doesn't list is still `refused`.
- `claim` refuses a frequency the bench doesn't list (no receiver channel, not in `bench.tx`). Receiving needs no
  claim; the HIL tools claim anyway, and a claim keeps another session's job off the frequency.
- `capture` sends the receiver's wideband samples, cs8 (int8 I, Q; full scale 127), at the front end's rate, with up
  to `pre_s` seconds from before the request (the I/Q history, section 9), at most half of what the history holds
  (the other half is room for the client to be behind; about 0.9 s on a board). The receiver isn't retuned: `gain` and
  `offset_khz` are noted in the metadata and otherwise ignored, and a frequency outside the window is `refused`.
  `rfgbench.py capture --quiet` holds the modem in a session of its own for the capture, so no other session's job
  transmits during it (a `hold`, section 14.4).
  `meta` is what `FILE.json` holds: `freq` and `center` (Hz), `fs`, `fmt` `"cs8"`, `gain`, `ppm`, `ppm_source`, `ppm_tol`, `ppm_ref`, `lo_ppm`, `fs_ppm` (what's left in the samples), `freq_tol_hz` (section 14.7), `t0` (UTC of
  sample 0), `seconds`, `overflows`, `gap_samples`, `clip_pct`, `pre_s`, `scale_db`. `gap_samples` counts the
  samples the capture doesn't have: those the history overwrote before they went (sent as nothing: the client
  fills them from `sc`) and the board's filler where the front end lost samples (zeros, kept in the history with
  where they are; their frames are flagged 1). `overflows` is 1 when there are any. A front end with a wider ADC gives its low
  bits, where a bench signal is: `scale_db` is how far cs8's full scale is under the ADC's (24.08 on a PlutoSDR:
  ×16, clipping over -24 dBFS; 42.14 on the LR2021: ×128, clipping over -42 dBFS, its noise about 2 counts rms at
  53.5 dB gain; a level in the capture less `scale_db` is the ADC's dBFS). The board's `WS /iq?rate=wide` cs8 and cu8
  have the same gain, and their `start` message gives `scale_db`.
- `trigger` cuts the channel at `freq` from the wideband history: mixed to 0 Hz, low-pass filtered to `bw` (a
  Hamming-windowed sinc, 8 taps a decimated sample), decimated to about 48 kS/s (`fs / round(fs / 48000)`, the
  metadata's `rate`). It learns the floor as the median 1 ms block over the first `floor_s` (1 s; from the history
  when it is warm, else live; blocks of exact zeros left out, as a channelizer's output quantizes a quiet band to
  zero, and -100 dB when every block is), unless `floor_db` is given, and says `armed`. It fires when `min_ms` blocks in a row
  are `threshold_db` over the floor, then sends from `pre_s` before the rise (as far as the history goes) to
  `post_s` after it; with `until_end`, to `post_s` after the last block over half the threshold, at most `max_s`
  after the rise. Samples are cf32 or cs16, full scale 1.0 = cs8's 127. Nothing in `timeout_s` (60) is
  `no_signal`; its message gives the floor, the loudest 1 ms block since it armed, and how many times it fell behind
  the history (restarted at its oldest sample, the run so far lost). `meta` is the daemon's: `freq`, `center`, `fs` and `rate` (the channel's), `wide_fs`, `fmt`, `bw`,
  `t0`, `trigger_time`, `signal_start_sample`, `trigger_sc`, `level_db`, `floor_db`, `snr_db`, `threshold_db`,
  `seconds`, `samples`, `pre_s`, `ppm`, `ppm_source`, `ppm_tol`, `ppm_ref`, `lo_ppm`, `fs_ppm`, `freq_tol_hz`, `corr_hz` (where the channel was mixed from, past the nominal offset, for the crystal; section 14.7), `gap_samples` (output samples lost, and the wideband filler in what it sent, in
  output samples), `clip_pct`, `scale_db`. The engine filters on its own thread
  (up to twice the input since the last tick), about 20 multiplies a wideband sample for one trigger.
  With no wideband history but a channelizer's own outputs (rdofradio `--fpga-chz`; `info`'s window says
  `"iq": "channels"`, else `"wideband"`, or `"none"`), the receiver keeps each channel's outputs for 2.5 s instead,
  each with the NCO offset it was mixed from. `trigger`, `track`, `capture` and `rx` on one of its channels (within
  3.25 kHz of one) take that channel's I/Q from it, pre-roll and floor as from the wideband history: no filter, `bw`
  the channel's, the AFC's NCO steps taken out (a carrier stays where it is through a step). A `capture` there is the
  channel's: cs16 (or `cf32` with `fmt`) at about 48 kS/s, centered on `freq`, the ready line and meta with `fmt`,
  `"channel": true`, `bw`, `wide_fs` and `wide_center`. At another frequency the request gets a tap of its own, as
  `bursts` does: in the window, the center stays and a channel is put on the frequency (`{"note": "tuning the
  receiver to F MHz for this request (a tap, the center as it is)"}`); outside it, the center moves as for any
  request there. The tap lasts as long as the request, or as long as a request that found it meanwhile. `busy` while
  another request uses that port's window, refused while a session's tune holds it (put the frequency in the tune's
  `taps`), `unsupported` on a bench that can't tune. With `rx_port: 2` the same, from port 2's channels (its taps)
  where the block has two inputs; port 2 shares port 1's center, so a frequency outside the window is tuned on
  port 1 first.
- `bursts` and `listen` send the receiver channel's bursts at `freq` as `dmr-bursts` records (section 6.3's fields
  with the daemon's names: `t`, `dt_prev_ms`, `grid_err_ms`, `slot_ab`, `sync`, `kind`, `cc`, `cfo_hz` (the burst's carrier
  from its true frequency, the crystal taken out: section 14.7), `cfo_tol_hz`, `level_dbfs`, `dev_hz`, `pi`, `lcss`, `fec`, `lc`, `raw_hex`; no `sym_err` yet), the summary the daemon's (`bursts`, `kinds`,
  `first_t`, `last_t`, `seconds`, `cfo_hz`, `level_dbfs`, `ended`). Beyond the daemon's: `sync_errors` (the sync
  field's bit errors against the pattern it matched; an EMB burst's: its EMB's), and `cach`, the 24 bits heard
  before a BS-sync burst as 6 hex digits in air order (the first bit the top bit), with its TACT decoded through
  Hamming(7,4): `cach_at`, `cach_tc`, `cach_lcss`, `cach_tact_errors` (0 or 1: the code always decodes, so 1 may be
  a worse error read as one); `"cach": null` on other bursts. The CACH is sliced with the burst's own levels, so a
  key-up's first CACH may be the ramp. The summary adds `lost` (`overflows`, `dsp_skipped`, `decode_dropped`,
  `queue_drops`: what the whole receiver lost while the stream ran, counts, not this channel's alone) and
  `complete` (true: nothing lost and no record dropped, so a burst missing was not heard on the air). `info`'s
  `features` names both (`bursts_cach`, `bursts_lost`). `bursts` includes idle bursts (a repeater's hang
  is all idle); `listen` leaves them out. The bench's own transmission is in them: the receiver hears it as any
  other signal. BS-sync bursts (a repeater's outbound) carry the slot from their CACH; `t` and `sc` are at the
  sync's center, the same point as an outbound job's records. Several streams can run at once, one a channel.
  With `seconds`, the client ends the stream itself 5 s past it if the gateway hasn't, and writes the summary, so
  `--out` is always complete.
- `bursts` with `"envelope": true` also measures the channel's carrier envelope, as the bench analyzer does on a
  capture, so a test needs no I/Q for a transmitter's keying. The channel is cut from the history as `trigger`'s is
  (`env_bw`, 12500), its floor the median 1 ms block over the `floor_s` (1) before the request unless `floor_db` is
  given (blocks of exact zeros left out: a channelizer quantizes quiet to zero, and the floor would sit under any
  residual carrier). A measured floor follows a close carrier: it is at least 40 dB (30 + `on_db`) under the strongest 1 ms
  level seen in the last second or coming in the next 15 ms, so the carrier keys 30 dB under its own level and a receiver's
  quantization at low gain doesn't. A `floor_db` the tool gives is used as given. The 0.1 ms power envelope (a centered mean) is keyed at `on_db` (10) over the floor and unkeyed under
  `off_db` (`on_db` - 3); an edge is interpolated between two outputs. A ramp runs from the envelope leaving the noise
  (`on_db` - 4 over the floor) to 3 dB under the plateau (the median 1-3 ms in from the edge), and back at the
  key-down; a step is the 1 ms envelope moving over `step_db` (3) in 1 ms, from 2 ms in to 2 ms before the key-down.
  Segments under 0.5 ms are left out. Each keyed segment is a record once its bursts are in (up to 0.5 s after its
  key-down): `{"segment": {"t", "up_ms", "down_ms", "t_down", "on_ms", "ramp_up_ms", "ramp_down_ms", "level_dbfs",
  "end_dbfs", "peak_dbfs", "min_dbfs", "clip_pct", "power_steps", "steps", "bursts", "burst_sc", "burst_t",
  "unexplained_ms", "up_sc", "open_start", "open_end", "gap"}}`. `t` and `t_down` are UTC at the edges, `up_ms` and
  `down_ms` from the stream's start (the summary's `envelope.t0`), `level_dbfs` and `end_dbfs` the plateaus after
  the key-up and before the key-down, `peak_dbfs` and `min_dbfs` the 1 ms envelope's extremes 2 ms in from either
  edge, `clip_pct` the I/Q components at the ADC's rails over it, `steps` `[ms, dB]` (at most 8; `power_steps`
  counts all). `bursts`, `burst_sc` and `burst_t` are the stream's bursts whose sync center is inside it (the same
  `sc` and `t` as their records); `unexplained_ms` the keyed time no burst's 27.5 ms covers: a PA left up, a carrier
  where per-burst keying is expected. A segment keyed when the stream began, or cut by lost samples, is
  `open_start` (no ramp up), `open_end` (no key-down, `null` figures) or `gap`. A ramp is `null` where the carrier
  didn't come up from the noise or go back to it (a repeater's hang). The summary adds `envelope`: `t0`, `bw`,
  `rate`, `gain`, `floor_db`, `floor_used_db` (the highest floor it keyed against), `noise_dbfs` (the 1 ms envelope's 10th percentile, the analyzer's noise), `dbm_offset`
  (dBFS to dBm, rough: the floor taken as thermal noise in `bw` with a 3 dB noise figure; `dbm_source` "noise"),
  `clip_pct`, `segments`, `segments_dropped`, `power_steps`, `overlaps` (bursts starting under 27.5 ms after the one
  before) and `overlap_ms` (at most 16), `unexplained_carrier` (`[up_ms, unexplained_ms]` of each segment with over
  5 ms, at most 16) and `unexplained_ms`, `gap_samples`, and `reader`: how its reader kept up with the history
  (`out_waits`, ticks it stopped for the client's output room; `tick_max_ms`, the longest between two ticks;
  `slack_min_ms`, the least it was ahead of the history's oldest sample, -1 from a channel tap). `info`'s `features` says `bursts_envelope`. The cut costs
  what a `trigger`'s does (about 20 multiplies a wideband sample); `listen` takes no envelope.
- `capture` with `"raw": true` sends the ADC's own samples, cs16 (int16 I, Q; 12 bits, LSB aligned, full scale 2048), at the front
  end's rate, nothing filtered: `rfgbench.py capture --raw`. `seconds` long, from when it starts: no pre-roll, and no history
  behind it. `rate` (520834-61440000 S/s, `--rate`) gives it a rate of its own: the chip changes for it and back after (the
  receiver is deaf through it anyway), and nothing transmits meanwhile, since the transmitter shares the rate. After it the
  transmitter goes on where its stream would have been without the pause (a transmission under way has a gap the capture's
  length), the receiver makes up what its silence came short of or leaves out what it ran over, and both calibrate again;
  any move the calibration still finds, it takes up. `gain` (dB) is the RX gain for the capture, the receiver's own
  again after (`--gain`; without it, the receiver's). The front end
  is tuned 10 % of the rate above `freq` when `freq` isn't within 35 % of the rate of where it is, so any frequency the chip
  tunes works; `ready`'s and `meta`'s `center` say where. `info`'s `features` says `capture_raw` (and `measure`, section 14.12, the analyses a plan can ask for); a receiver without it answers `unsupported` (today a PlutoSDR running
  `--fpga-chz` has it). Its DMA blocks (up to 32 MB each) are all queued before the first sample, so the DMA fills them back to
  back and its samples are in a row; if the ADC core's DMA overflow flag says otherwise, it fails (`unavailable`) rather than
  hand over a gap. They're copied to memory before the first goes out, so its length is what the DMA memory holds: about 2.5
  s at 19.872 MS/s on a PlutoSDR with 256 MB of CMA (`unavailable` otherwise, saying why). The receiver is deaf for about
  0.8 s more than the capture (the blocks are set up and copied), and the log says how long in one line. One at a time; a
  second waits its turn. **While it's made the receiver hears nothing**: the channelizer is off, and each bursts stream gets
  filler and counts the samples lost (`complete: false`). The loop goes on turning on that silence, so the transmitter and every
  count keep real time: a transmission keeps going, and a capture can catch its own board's. No reboot, and the bitstream stays.
  `meta` is as `capture`'s, with `fmt` `"cs16"`, `raw` `true`, `bits` 12, `full_scale` 2048, `clip_pct` (the rails, I and Q),
  `scale_db` -24.08 (a level from cs16 scaled by 32768, less this, is the ADC's dBFS). `t0` comes from when the DMA block ended.
  `gain` in a raw capture's `meta` is the gain the chip reports for it (`null` when the front end can't say), `peak_dbfs` its
  largest I or Q against full scale (`null` when nothing measured it), `rx_port` the port it came from. `ready` comes once
  the samples are being taken, at the capture's rate, tuning, port and gain (after any rate change, which restarts the
  receiver and takes about 1.5 s on a PlutoSDR): its time is the first sample's UTC, so a client that keys on `ready` is
  heard from the capture's start. It comes after any capture ahead of this one, too. A receiver that can't say when its
  samples start sends it when the capture is in. `ready` has `rx_port` and `gain` (as the chip took it, else as asked;
  `null`: the receiver's own). `bursts` with `raw` does the same.
- `rx_port` (1 or 2, default 1) picks the receive port a raw capture takes, on a front end with two (`info`'s `rx_ports` is
  2 and `features` says `rx_port`): `rfgbench.py capture --raw --rx-port 2 --gain G`, and the same on `dmr-bursts --raw`.
  Port 1 is the receiver's own. Port 2 is the chip's second receive input, for a signal wired to it through fixed
  attenuation: the capture runs at `gain` (dB) with that port's gain control in manual, so `gain` is required with it. The
  receiver's own port keeps its gain and its gain control, and the second port's gain and gain control go back to what they
  were after the capture. Only the port's own two DMA channels are on for the capture, so its samples are the same 4 bytes
  as port 1's and `rate` has the same limits; a design that keeps other channels on gives wider samples, and the port's I
  and Q are picked out of each. `clip_pct`, `peak_dbfs` and every level are the captured port's. The refusals:

  | Request | Error |
  |---|---|
  | `rx_port` not 1 or 2 | `bad_request` |
  | `rx_port` 2 without a numeric `gain` | `bad_request` |
  | `rx_port` 2 on a front end with one port (`rx_ports` 1) | `unsupported` |
  | `rx_port` 2 without `raw` while the receiver hears on its own port alone (`ports` has one entry) | `unsupported`, naming `port_mode` |
- `bursts` with `"ramp": true` (it implies `envelope`) also measures each burst's PA ramp on the gateway, with no I/Q streamed.
  The figures are those of 14.8.2, against the burst's own settled level and payload; the burst's decoded symbols place it, so
  voice B-F are placed as well as a burst with a sync. Each is a record once what follows the burst is in (about 24 ms after its
  sync): `{"ramp": {"t", "sc", "slot", "kind", "first", "align_ms", "settled_db", "ripple_db", "rise_ms", "rise_30_3_ms",
  "overshoot_db", "overshoot_t_ms", "settle_1db_ms", "settle_0p5db_ms", "sym1_db", "err5_mean_db", "err5_abs_db", "err12_mean_db",
  "err12_abs_db", "fall_ms", "fall_3_30_ms", "pre_db", "empty_slot_db", "f_first1ms_hz", "f_first1ms_unreliable", "f_next2ms_hz",
  "f_next2ms_unreliable", "dev3_hz", "clipped"}}`. `sc` and `t` are the burst's sync center, as in its burst record. `align_ms` is
  how far the symbols moved it from there. `first`: over 90 ms after the burst before. `clipped` counts inputs at the rails over
  the payload, `null` on a channel from the FPGA, where nothing counts them. The summary's `envelope` gets `"ramp": {"measured",
  "lost", "dropped", "edge_res_us"}`; `lost` bursts' samples had gone, `dropped` ones went unmeasured because too many were
  waiting. `edge_res_us` is what the channel's bandwidth allows: set `env_bw` wider to see a faster edge. `info`'s `features` says
  `bursts_ramp`. It keeps the channel's last 0.68 s of outputs (256 KB, PSRAM on a board).
- `bursts` with `"ramp": true, "trace": true` adds the envelope about each burst's two edges to its `ramp` record, for a plot
  of the PA's ramp: `"trace": {"t0_ms", "dt_ms", "db": [...]}` about its start and `"tail": {...}`, the same, about its end.
  Without `ramp`, `trace` is ignored. `info`'s `features` says `bursts_trace`. It works the same on a live stream and with `raw`.

  | | `trace` | `tail` |
  |---|---|---|
  | time 0 | the leading edge of the burst's first symbol: `rise_ms`'s zero | the trailing edge of its last symbol: `fall_ms`'s zero |
  | span | -4.0 to +2.0 ms | -2.0 to +4.0 ms |

  Negative is before, as in `rise_ms` and `fall_ms`: a carrier that reaches -3 dB 0.3 ms before the first symbol has
  `rise_ms["-3"]` -0.3 and crosses -3 dB at -0.3 ms in `trace`. `db[i]` is at `t0_ms + i * dt_ms`. `t0_ms` is the first point's
  time, the first output at or after the span's start, so it is within a step of -4.0 (`tail`: -2.0), not on it. `dt_ms` is one
  output of the channel: 1000 / `rate` of the summary's `envelope`, 0.020833 ms at 48 kS/s (a raw capture at a multiple of 48000
  S/s, or a live stream at a rate 48000 divides), 289 points a trace. Each point is the 0.1 ms envelope the figures are taken
  from (`overshoot_db`, `settled_db`; the mean power of the outputs within 0.05 ms, 5 of them at 48 kS/s), nothing smoother, in
  dB against the burst's `settled_db`, one decimal, no lower than -60.0. The crossings of `rise_ms` and `fall_ms` are of the
  outputs themselves, placed where that envelope holds: on an edge that takes 0.3 ms or more a trace's crossing is within a few
  hundredths of a ms of them; a faster edge looks up to 0.1 ms wider in the trace. As the figures, a trace is what `env_bw`
  lets through (`edge_res_us`).

  A trace is shorter where the samples kept start or end inside its span (a burst at the start or end of a capture): the points
  there are left out and `t0_ms` is the first one's time. At most 320 points go, the later ones left out (an output rate over
  53 kS/s). `null`: no point of the span is kept. A record with both is about 4 KB (289 points each), against 0.7 KB
  without, so the stream takes a capture's output buffer (256 KB, PSRAM on a board) and 9 KB more while it runs; a record that
  finds no room is counted in the envelope's `dropped`. `rfgbench.py dmr-bursts --trace` (it implies `--ramp`).
- `bursts` with `"raw": true` does the same from a raw capture of its own (as `capture`'s, above) instead of the receiver's
  channel: `rfgbench.py dmr-bursts --raw [--ramp] [--rate R] [--gain G] [--rx-port N]`. Anywhere the front end tunes, at `rate` (a multiple of 48000 in
  528000-61440000 S/s, default 2400000), `seconds` long (default 5). Once the samples are in, the gateway mixes the channel to
  0 Hz, filters it to `env_bw` and takes it to 48 kS/s (as the envelope's cut), runs its own DMR decoder on that, and sends the
  bursts, the envelope's segments and, with `ramp`, the ramps, as a live stream's: only the results go, no I/Q. `ready` adds
  `raw`, `fs`, `center` (MHz), `rx_port` and `gain` (as asked; `null`: the receiver's own); `{"captured": {"t0", "samples", "fs",
  "center", "clip_pct", "bits", "rx_port", "gain", "peak_dbfs"}}` comes when the samples
  are in (`clip_pct`: the ADC's own rails, I and Q; `gain`: what the chip reports for the capture; `peak_dbfs`: its largest I
  or Q against full scale), then the records, then `done` (`reason` `"time"`, with the capture's `rx_port` and `gain` again; `complete` is about the
  decoding alone: the receiver's own losses during the capture aren't its). The burst's `sc` counts the capture's samples from
  0, `t` from its `t0`; the floor is learned over the capture's first `floor_s` (give `floor_db` when it starts keyed).
  `cfo_hz` is from the channel's center, the crystal taken out as the receiver's. The receiver is deaf for the capture, as a
  raw `capture` makes it; the processing after runs beside it (a quarter million samples a tick). `info`'s `features` says
  `bursts_raw`. `gain` and `rx_port` are a raw `capture`'s (above).

### 14.3 Jobs

`run` doesn't run a program: the client reads the bench tool's command line (`bench_tx.py` and `bench_repeater.py`,
the tools the HIL tests run on the daemon's modem) and sends the job it describes; the gateway does it with its own
DMR stack and transmitter and answers in the tool's output (its JSON lines on `out`). `job` is the tool's options,
by their long names with `_` for `-`:

```json
{"tool": "bench_tx", "freq": 438.1125, "cc": 2, "power_dbm": -10, "cmd": "voice", "listen_after": 0,
 "src": 9990301, "dst": 9990199, "private": true, "superframes": 6, "family": "ms", ...}
```

A field the gateway doesn't read for that job is refused (`--<field> isn't done by this gateway for this job`) when
its value asks for something (not null, false, 0 or ""), so a job never runs without an option it was given. The
tool's own `ambe` (its bytes come as `ambe_hex`), `port` and `verbose` pass.

- `bench_tx` `voice`, `csbk`, `data` go out through the bench's TX path (section 7: the SDR modem, `bench.tx`'s
  frequencies, key time and power) in DMO timing, one burst every 60 ms; `listen` (and `listen_after`) reports what
  the receiver channel at `freq` hears, as the tool's `--json` lines and per-call summaries.
- `bench_tx` `raw` keys the client's own bursts, as they are: `bursts`, 33-byte bursts as hex (66 digits each), an
  array of strings or one string with commas, up to 128. They go out back to back as `voice`, `csbk` and `data`
  do (one every 60 ms, the same gates: claim, lease, `bench.tx`, `max_key_s`, power), never framed again (on a
  roamer, through the raw SDR modem), with `listen_after` to hear the reply. The control byte comes from each
  burst's sync (voice sync, data sync and its slot type) or, for voice B-F, its EMB; a burst with neither is
  refused. The gateway builds nothing: a data packet's preambles, header and blocks, privacy included, are the
  client's. There is no `slot`: DMO timing has none.
- `bench_tx` `outbound` sends a repeater's idle outbound on `freq`: a BS-sync idle burst every 30 ms on both
  slots, each with the CACH as an MMDVM sends it (AT 0, TS1/TS2 alternating) and `cc`, keyed from the first slot
  for `seconds` (0.5-60) with no handshake. `slots` (`1,2`, `1` or `2`) picks which slots' records are written;
  both go out. The slot clock is the modem's own and never steered: a jump is counted in `skips`. Records: one
  `start` (`freq`, `cc`, `slots`, `first_slot`, `rate`, `period_samples`, `period_ms`, `sync_off`, `sc0`, `t0`,
  `ppm`), then one per burst with `slot`, `sc` and `t` at the sync's center (the TX sample clock: the slot's start
  plus `sync_off`, 775 at 48 kS/s), then `summary` (`slots`, `ts1`, `ts2`, `skips`, `seconds`). It doesn't go
  through the router: on a roamer it takes the raw SDR modem (the roamer pauses, a call it was sending cut) and gives
  it back after. On the W12 a key-up this long is one streamed transmission in 1.35 s
  runs; their seams are in lr2021-iq.md R3.49. A run is 45 slots less the seam's skip, so every seam falls at one
  place in the slot (`CONFIG_RDOF_LR2021_SEAM_AT`, by default the burst's last 5 symbols before the CACH), off
  the sync; the log's `TX: ... long key-ups` line gives the run length and that place.
- An `outbound` with `voice` also carries voice calls in its slots, as a repeater's downlink does: a list of up to
  8 calls, each `{"slot": 1|2, "src", "dst", "group" (true), "start_s" (0), "superframes" (3), "headers" (3),
  "late" (-1), "terminators" (3), "pi", "ambe_hex"}`. A call is BS bursts on its slot, one every 60 ms: its voice
  LC headers, then voice superframes (voice sync on A, the EMB with the job's `cc` and the call's embedded LC on
  B-E), then its terminators with LC. `late` 0-5 is a late entry: no headers, and the first superframe starts at
  voice burst A-F (`headers` 0 alone is `late` 0). `ambe_hex` is the call's own AMBE frames (9 bytes each), else
  silence. A call starts `start_s` after the key-up, rounded to a slot of its number, and no earlier than the
  first slot still to be queued. Each slot's calls can't overlap, and every call must end before `seconds`; the
  slots of the other number keep their own calls and idle bursts, so one slot can be mid-call while the other's
  call starts, or goes on after it ends. Refused before anything keys, with the option named: a bad field, an
  overlap, a call past `seconds`, `late` with headers, and a bench whose platform can't push voice (`unsupported`).
  The bursts go to the duplex modem as its host's `DMR_DATA1` / `DMR_DATA2`, in the slot queue of their number
  (prebuffer one). Slot k's burst goes when the slot clock's next slot to queue is k - 1, or earlier behind the
  call's burst for k - 2, so it lands in k; one whose slot is already queued (the engine was late) is dropped
  and its slot is idle (`"late": true` in its record). On an MMDVM modem (`--mmdvm`) the first slot to queue is
  0.75 s after the key-up at the earliest: `DMR_START` holds its queues unread for 600 ms, and it takes each burst
  about 106 ms before air (tier3-hat.md E2, E3), so a call asked for earlier starts there. Each timeslot's queue is
  flushed (`DMR_ABORT`) before the job's first burst on it, so nothing an earlier owner left plays first. Its
  slot clock is placed by a receiver channel on `freq` (the site's, or a session's tap): the third of three bursts
  heard a slot apart on alternating timeslots (the modem's first slots after a key-up are off its grid,
  tier3-hat.md H12), else from when the modem keyed (the records' times are then only as good as that, about
  0.1 s). The calls are placed and their bursts queued only once the hold is over (H14); the slots before then
  are idle in the records. A jump of the slot clock (`skip`) can put a burst queued
  across it one slot of its number late; the log says so. Records: a voice slot's record names its burst (`sync`
  `BS_DATA`, `BS_VOICE` or `EMB`; `kind` `VLC_HDR`, `VOICE_A`-`VOICE_F` or `TERM_LC`; `call` (1-based), `src`,
  `dst`, `burst` (from 0)) in place of `IDLE`; a `call` record follows each call's last slot (`index`, `slot`,
  `src`, `dst`, `group`, `first_n`, `last_n`, `bursts`, `late`, `late_entry`); `summary` adds `voice` (`calls`,
  `ts1`, `ts2`: voice bursts sent; `late`). The log has a line a call (its slot, from, to, bursts, first slot).
- `family` on `voice`, `csbk` and `data` (`ms`, `bs`, `ts1`, `ts2`), a voice job's `headers`, `terminators` and
  `late` go out as asked: every job takes the raw SDR modem (a roamer's parked, given back after). `outbound` is BS
  only. On rdofradio's SDR modem in DMO, `bs` holds one carrier through a call and the others key each burst on its
  own, as a radio does; a `raw` job follows its first burst with a sync (none: one carrier).
- A carrier offset, for a receiver's bit errors against frequency error: `offset_hz` (`--offset-hz`, ±2500 Hz at
  most, so a 12.5 kHz channel's signal stays inside it) sends a `voice`, `csbk` or `data` job's bursts that far
  from `freq`; the claim, the lease and the plan check stay on `freq`. `offset_sweep` (`--offset-sweep FROM:TO:STEP`,
  Hz, STEP toward TO, 200 steps at most, every one within ±2500) steps one voice call through the offsets, each step
  `superframes_per_step` (`--superframes-per-step`, 1) superframes long; the call has steps × that many superframes
  (`superframes` left out, or equal), an `ambe_hex` looped to fill them. The headers go with the first step, the
  terminators with the last. Refused, before anything keys: a sweep with `calls` above 1, with `offset_hz`, on
  another command or past the limits, and either one on a bench whose transmitter can't move its carrier
  (`unsupported`; rdofradio with an MMDVM modem). A job with either takes the raw SDR modem, as `family` does. Each
  step starts with a record before its first burst:
  `{"type": "step", "step": k, "steps": n, "offset_hz", "t", "superframes": [first, last], "bursts": [first, last]}`
  (superframes from 0 counted from the call's first, bursts from 0 counted with the headers; `t` the first burst's
  hand-over plus 60 ms a burst, the step's modeled start on air). A constant `offset_hz` logs one line. The W12 moves
  its synthesizer per transmission rather than spending the samples' ±4064 Hz (a DMR burst's frequency peaks near
  3.7 kHz): a DMO burst is a transmission of its own, and a continuous one (a BS family's) ends where the step
  changes and keys again at the new carrier, so a sample or two at the seam may go. The Pluto turns its I/Q.
- A lead before each voice call's first header, for a receiver's sync hunt: `lead_ms` (`--lead-ms`, 0-2000) and
  `lead` (`--lead`): `carrier` (the default), an unmodulated carrier; `idle`, idle bursts (the idle message, the
  job's `cc`) in the job's `family`: `bs` on both slots every 30 ms with the CACH, as `outbound` sends (the header
  follows on TS1 with its own CACH); `ms`, `ts1`, `ts2` one in the call's slot every 60 ms, each keyed on its own as a
  radio keys each burst. The header follows the lead's end with no gap; the rest of the call goes as without a lead
  (on rdofradio's SDR modem in DMO a `bs` call stays on one carrier from its header on; in the other families each
  burst is its own key-up). The lead as sent is `lead_ms` rounded to a symbol
  (carrier), 30 ms (`bs` idle) or 60 ms (idle in one slot). `lead_ms` 0: the header is the key-up's first burst, as
  without a lead. With `calls` above 1 each call gets the lead: each call is its own key-up, `gap_ms` (120) after the
  last one's bursts went out. Leaving both out is the job as before. Refused before anything keys: `lead` without
  `lead_ms`, a value out of range, either on another command (`bad_request`), and a bench whose transmitter sends
  no lead (`unsupported`, `info.features.lead` false: an MMDVM modem, which keys up on its own; the W12; a build
  without the Rust). Only rdofradio's SDR modem sends it; a job with one takes the raw SDR modem, as `family` does.
  The log's start line names it (`voice on 446.1000 MHz cc 1, an idle lead 600.0 ms`), and before each call's first
  burst a line and a record: `{"type": "lead", "call": k, "lead", "lead_ms", "key_t", "t", "key_to_sync_ms"}`
  (`lead_ms` as sent; `key_t` the first burst's hand-over, as a step's `t`; `key_to_sync_ms` the modeled time from
  the key-up's ramp to the header's sync center; `t` = `key_t` plus that, the header's sync as the bursts' records
  time it).
- What goes on air before a voice call's first header with no lead: on the SDR modem, the header's own ramp (4
  symbols, 0.83 ms) and then the header: 70 symbols, 14.58 ms, from the first sample with power to the header's sync
  center (host-tested, `keylead`). The bench's side adds nothing: the modem is set up (version, frequency, config,
  mode) before the first burst is handed over, and the first burst goes at once. An MMDVM modem keys up and sends
  its own preamble, then `tx_delay` (SET_CONFIG's, 100 ms from rdofradio), before the first burst it was given: about
  0.65 s measured on a hotspot hat, so about 0.55 s of the modem's own. `tx_delay` is its only knob, in 10 ms steps
  on top of that, so a lead under about 0.55 s can't be had from one.
- `bench_repeater` runs a duplex repeater with no network on the job's `rx` (a receiver channel that decodes DMR;
  where none does, the receiver tunes there for the job, as for any job that hears; on rdofradio that channel decodes the job's `cc` while it runs) and `tx` (a TX frequency) for `seconds`: `slots`, `hang` (T_MSInactiv), `call_hang`, and idle beacons every
  `beacon` seconds from `beacon_phase` on (a local BS_Dwn_Act into its receive path, the hang `beacon_len`; skipped
  while keyed). Its records are the tool's: `wakeup` (a BS_Dwn_Act heard: `src`, `slot`, `while_down`), `rx` (each
  burst heard: `slot`, `control`, `rssi`, `dt`, and the CSBK opcode, LC or voice frame), `lost`, `key`, `beacon`,
  then `summary` per slot (wakeups, voice frames, data types). `rx_offset`, `tx_offset` and `port` are
  `unsupported`: the gateway's own receiver and transmitter.
- `bench_repeater`'s `mode` (`dmr`, the default; `p25`; `nxdn`; `dstar`; `ysf`) picks the protocol. A P25 or NXDN repeater runs on
  a duplex MMDVM modem in that mode (rdofradio `--mmdvm`; elsewhere `unsupported`, and `info.repeater_modes` lists
  the modes a bench runs): each frame the modem hears goes back to it to send, as heard, NAC or RAN, status symbols
  and bit errors included. `cc`, `slots`, `hang` and `call_hang` are DMR's and ignored; `beacon` is refused. Its
  records: `rx` per frame (`{"mode": "p25", "duid": "hdu"|"ldu1"|"ldu2"|"tdu"|"tdulc"|"tsdu"|"pdu", "nac": N,
  "rssi": N}`, the NAC as heard with no error correction; NXDN `{"mode": "nxdn", "rssi": N}`; `rssi` the modem's raw
  value, -1 none), `key` (true at a transmission's first frame, false at a P25 terminator or a loss), `lost`
  (always 0: no slots), then one `summary` (`{"mode": "p25", "ldu1": n, ..., "lost": n}`, or NXDN's `"frames": n`).
- `mode` `dstar` and `ysf`: the modem's own D-STAR or YSF mode: its firmware demodulates and modulates, the job only
  hands frames back. With `rx` and `tx` apart it relays as P25 does; with `rx` equal to `tx` (a simplex modem too)
  it's a parrot: it holds each call and plays it back 1 s after the call ends, a frame each frame's air time (D-STAR:
  the header, a voice frame every 20 ms, the EOT; YSF: each 120-byte frame every 100 ms, its terminator last), about
  100 s of YSF or 3 minutes of D-STAR at most. The same frequency is refused for the other modes. A YSF `rx` record
  is `{"mode": "ysf", "hex": the frame's 120 bytes (sync first), "rssi"}`, its summary `"frames"` and `"lost"` (a
  call ends at YSF_LOST or with its own terminator). Its `rx` records: the header (`{"mode": "dstar", "header": {"my", "sfx", "ur", "rpt1", "rpt2", "flags"
  (hex), "crc_ok"}, "hex", "rssi"}`, callsigns as sent, space padded), each voice frame (`"ambe"`, 9 bytes hex; `"sd"`,
  the 3 bytes of slow data), and `"eot": true`; `key` follows the transmitter (the parrot's playback). The `summary`:
  `"headers"`, `"frames"`, `"eot"`, `"crc_bad"` (headers whose CRC failed), `"lost"`.
- An option the gateway can't honor is `unsupported` with the option named, before anything keys. `power_dbm`
  (dBm at the antenna; `power`, 0-255, the older form) is clamped to `bench.tx.max_dbm` or `rf_level`, and the
  refusal or note says the dBm (rdofradio: see 14.4).
- Noise on a transmitting job (`voice`, `csbk`, `data`, `raw`, `outbound`): `noise_bw` (`--noise-bw`) with `cn_db`
  (`--cn-db`) or `noise_dbm` (`--noise-dbm`), `noise_offset_hz` (`--noise-offset`), `noise_seed` (`--noise-seed`),
  as section 14.6's noise; `power_dbm` is the carrier's level and required with it. A bench without noise
  (`info.features.noise` false) refuses the run (`unsupported`); `listen` and `bench_repeater` refuse the fields.
- `dev_scale` (`--dev-scale`, a number, default 1.0) sets a transmitting job's DMR 4FSK deviation as a fraction of
  nominal (ETSI's +-1944 / +-648 Hz): 0.9 sends +-1750 / +-583 Hz, to check a receiver against a transmitter off
  nominal. It applies to `voice`, `csbk`, `data` and `outbound` (its voice calls and idle bursts) and to
  `bench_repeater`'s transmitter, for the job only; `listen` ignores it. Outside 0.5-1.5, or not a number, the run is
  `unsupported` naming `--dev-scale`, before anything keys. 1.0 is the same output as a job that doesn't name it,
  sample for sample. A job off 1.0 says so in its log (`--dev-scale 0.90: the DMR deviation is 0.90 of nominal`). It
  scales the SDR's own modulator (`rdof_mod_set_dev_scale`): the shaped frequency before it becomes I/Q (rdofradio, a
  PlutoSDR) or the frequency samples (the W12's LR2021, 32 Hz a count). The W12's samples stop at +-4064 Hz: the
  shaped signal swings up to about 3690 Hz at 1.0 (random symbols reach about 3200), so up to 1.1 nothing clips; past
  that the overshoots between symbols can (at 1.5, to about 5540 Hz; the symbol points, +-2916 Hz, never do), and
  the job's log says so. An MMDVM modem (`--mmdvm`) keeps its own deviation: a job off 1.0 is `unsupported` there.
  `info`'s `features` says `dev_scale` (false where it's refused); `rfgbench.py run` doesn't send a job off 1.0 to a
  gateway whose `info` doesn't say it (an older one sends at nominal).
- The tool's log lines (Python logging's `asctime message`, UTC) come as `err`, its records as `out`; the exit code
  is 0, 1 when the transmitter failed, or -9 with `killed` when the job ran past `max_s`. A TX job's `started`
  comes when it has the modem; `listen` starts at once.
- Files a job writes (`--ambe-out`) are the client's: the job sends their bytes as `{"file": name, "bytes": N}`.
- Ending a job now: a line `{"op": "end"}` on the job's own connection, any time after the request, or
  `{"op": "stop", "job": ID}` on another (ID: its `started`; a session's job only with that `session`). The job ends
  as its timer's end would: a `listen` (or a TX job's `listen_after`) sends its per-call summaries and its files, a
  `bench_repeater` closes and sends its `summary`, and the exit is 0. A key-up on the air goes out whole; the job's
  later key-ups and its `listen_after` don't. A job still waiting for the modem exits 0 and never keys. The log has
  `stopped by the client`. An `outbound` runs to its end (`refused`, or a note on its own connection). A
  `bursts` ends with its `done` (`reason` `"stopped"`), a `listen` op as at its `seconds`. A `capture` ends with the
  samples sent so far and its `done` saying as many (`samples`, `seconds`); a `raw` one still being taken stops at its
  next DMA block (rdofradio: up to 8 M samples, about 10 s at 768 kS/s) and sends what it took. A `measure` plan
  starts no capture after the one under way, sends its records and `done` (`stopped` true). A capture or plan still
  waiting for the receiver isn't ended (a note): close the connection to cancel it. Any other line after the request
  is answered with a note and ignored; closing the connection still cancels with nothing sent.

### 14.4 Arbitration

One SDR modem: a `run` with a TX job (and a `hold`) waits for it, in order; jobs of one session holding it go
straight on. A claimed frequency is the claiming session's: another session's `run` there waits. Receive ops
(`bursts`, `listen`, `capture`, `trigger`) never wait: the receiver is shared, and retuned only by a `tune` (or a
`trigger` or `rx` of its own, section 14.2), under which a request outside the window is `busy`. `wait_max` ends a
wait with `timeout`; a session that would wait on itself is `deadlock`. The modem's queue estimates come from each
job's `expect_s` (else its length as the gateway works it out).

While a request of a session waits on another session (or a request with no session), the session's running
`capture`, `bursts`, `listen` and `rx` grow by that time, and an armed `trigger` or `track` gets that much more
`timeout_s`: a test that starts a capture and then transmits still captures its transmission when its job queued.
A trigger that already fired keeps its length. `granted` carries `extended`, how many streams grew; waiting on the
session's own job extends nothing.

On rdofradio, a TX job borrows the SDR modem from the roaming transceiver for its length: a bench job comes first,
so the transceiver pauses at once (the network's calls wait; a call on the air is cut, what it queued dropped), the
job drives the modem in DMO, and the modem is set up again for the transceiver after the job. The hand-back waits 3 s after a job, and for as long as a session holds the modem (`hold`) or a request waits for it: back-to-back jobs keep the transmitter, and the TX LO stays where the last one put it (a Pluto's LO moved 300 MHz back and out again between jobs, each move a stall of the loop, once over a second). `info`'s `features` says `hold`. Only on the transceiver of `--mmdvm` (a
modem whose queue isn't the program's) does a call on the air end first, up to 10 s. A `bench_repeater` job does the same with a repeater in the transceiver's place:
the modem goes duplex, and the job's first key-up, heard back in the receiver's band, sets the inbound slot timing
(the transmit path's delay; the transceiver's own is restored after). An instance started as a duplex repeater
(`--duplex full`, or a config's duplex repeater) gives the job its transmitter the same way: the repeater stops (its
transmission cut), the modem goes simplex on the repeater's RX channel, the TX LO moves if the job's frequency needs
it, and after the job the LO goes back and the repeater starts again. On `--mmdvm` the repeater stops too and starts again after the job. A `bench_tx` `outbound` takes the modem the same way, as a
repeater's TX half keyed with no traffic; after it the modem is unkeyed, its role dropped, and set up again for the
transceiver. Its records' times are the modem's slot clock on the receiver's timeline plus the transmit path's
delay. On `--mmdvm` a duplex modem runs it, with `DMR_START` and `DMR_DATA1` / `DMR_DATA2`: the modem makes the CACH and its own
idle downlink, and the records' slot times come from a burst of it the SDR hears (or from the time it keyed, until
one is heard). A simplex hotspot has one transceiver and no CACH: an `outbound` or a `bench_repeater` there is
`unsupported`, naming that. The frequencies are `--bench-tx`'s. On an SDR the job transmits at `--tx-power`, or
lower when it asks a `power_dbm` under that (and under `bench.tx.max_dbm`): the SDR's gain turns down by the
difference for the job, down to the device's least gain (a Pluto's 89.75 dB of attenuation), then the samples scale
down for up to 30 dB more (squelch and sensitivity tests; a Pluto at +7 dBm reaches -112.75 dBm). The log says the
dBm; the `started` record's note says when the samples take part of it, and the least it sends when a `power_dbm`
is under that. A `power` 0-255 isn't applied on
an SDR (a job naming no power asks 0), and the note says so. A job's `dev_scale` sets the modulator's deviation
when the job takes the transmitter, and it goes back to 1.0 once what the job queued has gone out. The ESP32 boards run no repeater jobs (`unsupported`).

### 14.5 The client

`tools/bench/rfgbench.py --bench HOST[:PORT] SUBCOMMAND ...` (or `$RDOF_BENCH_LINE`; a name that isn't a host is a
gateway's DNS-SD name, any case or a unique prefix). `rfgbench.py find [--json] [--no-scan]` lists every gateway on
the host's networks with its address, device, version, receive window, frequencies by capability, TX bands and the
modem's state: the ones DNS-SD lists (a legacy unicast query out of each interface) and, for a gateway that doesn't
list itself, each address of the host's networks (a /22 at most) that takes a connection on 7373, asked for `info`.
A gateway DNS-SD lists on two networks is listed once (by its MAC, else its instance name; boards may share a device
name, and DNS-SD gives a second one's instance a suffix: `w12-rx-2`). Then `info`, `status`, `session`,
`claim`, `release`, `hold`, `run`, `capture`, `capture-trigger`, `dmr-bursts`, `listen`, with the daemon client's
options, and `tx fm`, `rx fm`, `tx am`, `rx am` (section 14.6), `tune --session ID [--center MHz|auto] [--gain dB|auto] [--taps
MHz...]` and `release --tune` of its own. Its stdout and stderr are the daemon client's (the
`READY` and `wrote` lines, the `rfoundry-bench:` notes, the JSON lines), and so are its exit codes: 0, 1, 3 nothing
heard, 69 the gateway can't be reached or can't do it, 75 busy or timed out, 77 refused. `run -- python bench_tx.py
ARGS` (any interpreter, any directory) sends the job; `--file` and `--out` files are written where the client runs.
On `run`, `listen`, `dmr-bursts`, `capture` and `measure` the first SIGINT or SIGTERM sends `{"op": "end"}` (section
14.3), so the job ends now with its summary, files (a capture's samples so far and its `FILE.json`) and exit code;
`CAPTURE_SOFT_END` in rfgbench.py says it does this for `capture` and `measure`; a second one (or 30 s with no reply, an older gateway) closes the
connection, which cancels it. `rfgbench.py stop JOB [--session ID]` ends a job from elsewhere.

### 14.6 Signal modes: tx and rx

A signal mode is a modulation other than DMR, as one table (`rdof/sigmode.h`; the list in `rdof/sdr/modes.h`): analog
FM (`fm`), analog AM (`am`), raw 4-level FSK (`fsk4`), the client's complex baseband (`iq`, transmit only) and
band-limited noise alone (`noise`, transmit only, where the transmitter adds noise: below) and a P25 site's
channel (`p25`, transmit only: below). `info`'s `signal_modes`
lists them: `{"tx": [names], "rx": [names]}`, with `tx_air` (`["ysf", "p25", "nxdn"]`) on an MMDVM modem, which
sends `fsk4` only as those airs' whole frames (below). The fields after the op's own are the mode's.

| op | request | replies |
|---|---|---|
| `tx` | `session`, `mode`, `freq`, `carriers` (`iq`), `power_dbm` (the carrier's level; or `power`), `noise_bw` with `cn_db` or `noise_dbm`, `noise_offset_hz`, `noise_seed` (noise, below), `max_s`, `wait_max`, the mode's fields; input bytes after the line | `{"tx": {"mode", "freq", "carriers", "rate", "seconds", "input_bytes"}}` (with noise: `noise_bw`, `noise_offset_hz`, `cn_db`, `noise_dbm`, `carrier_dbm`), queued / granted, `{"started": ID, "t"}`, `{"done": {"mode", "freq", "on_air_s", "input_bytes", "cut", ..., "tx_fault"}}` (the noise's fields too) |
| `rx` | `session`, `mode`, `freq`, `seconds`, `bw`, `squelch_dbfs`, `squelch_over_db`, the mode's fields | `{"rx": header}`, `{"rec": record}`, `{"pcm": {"stream", "seq", "n"}, "bytes": 2n}` + int16 LE, `{"gap": ...}`, `{"done": {"mode", "freq", "seconds", "samples", "gap_samples", "cpu_s", "summary"}}` |

- `tx` is a transmit job: it waits for the modem as `run` does (`expect_s` its length plus 3 s), on a frequency of
  `bench.tx`, at `power_dbm` (or `power`) capped by its `max_dbm` or `rf_level`, for at most `max_key_s`. On a W12, while the gateway's own roamer is
  transmitting it notes `waiting to transmit` and tries again each tick, for up to 10 s (then `busy`); rdofradio cuts
  its transceiver's or repeater's transmission instead (above). The source renders on the transmitting
  thread, so nothing on the network can make it stutter, except PCM that comes too slowly (counted in `underruns`).
  `done` comes once the last sample has gone out, or at `max_s` (`cut` true). `seconds` is the length the mode
  works out (FM: lead, program, repeats, the subaudio's end, tail).
- Transmit faults: `tx`'s `done`, and a `run` job that took the transmitter (bench_tx, bench_repeater) in a record
  of its own just before `exit`, carry `"tx_fault": {"ok", "zeros_ms", "gaps", "dry", "slips"}`, what the transmit
  stream did over the key. `zeros_ms` in `gaps`: zeros the device sent where the samples came late (the stream fell
  behind: a gap on the air, the timing kept); `dry`: times the device's queue ran out (everything after went out
  later); `slips`: times the stream fell behind for good and what it owed was let go. `ok` is true only when all
  four are 0: a clean key says so. No `tx_fault` at all means the gateway doesn't know (a W12; rdofradio on
  SoapySDR); rdofradio on a PlutoSDR (`--iio`) reports it. `status`'s `transmitter` has the same counts since the
  gateway started, and `last_zeros_ago_s` (null: never): zeros a few seconds ago with nothing keyed mean the stream
  is stuck behind (seen for hours on a Pluto after raw captures, every key mostly zeros), so a client checks it
  before a run; `"transmitter": null` where it isn't known. A client stops on a fault: rfgbench exits 74 (with a
  note on stderr) unless given `--continue-on-bench-error`, then it warns.
- Input: a mode that takes audio (FM's `pcm`) reads the bytes the client sends after the request line, int16 LE.
  The gateway reads only as its buffer empties, so TCP's flow control paces the client: send it all at once.
  While a retune holds the request back (a frequency outside the transmitter's reach), nothing past the line is
  read: the stream waits in the socket for the job.
  `input_bytes` in the header is what the job expects; `done` gives what came.
- `rx` cuts the channel from the wideband history as `trigger` does (`bw` 16000 by default, 1000 to 0.9 of the
  rate; about 48 kS/s) and feeds the mode's receiver. Without `squelch_dbfs` it first learns the floor (the median
  1 ms block over 0.3 s of history, exact zeros left out as a trigger's) and sets the squelch `squelch_over_db` (10) over it. The header gives `rate`,
  `bw`, `t0` and `sc0` (the first channel sample's UTC and wideband index), `seconds`, `floor_dbfs`,
  `squelch_dbfs`, `scale_db` and the streams asked for (`name`, `unit`, `rate`, `full`: the value at int16 full
  scale). A gap is `{"gap": {"sc", "samples"}}` (channel samples the history overwrote before they went: the
  client fills them) or `{"gap": {"sc", "filler"}}` (the front end's zeros, already in the stream). `seconds` is
  at most 3600.
- `rx`'s `done` gives `cpu_s`, the job's own CPU time in seconds by part: `read` (the history or the channel's
  outputs), `chan` (cutting the channel, when it isn't the receiver's), `demod` (the mode's receiver), `pcm` (the
  streams), `records` and `other`. On a W12 it's the bench line's task's run time; on Linux, the thread's CPU
  clock. A 30 s FM `rx` with its audio on a W12 took about 2.7 s reading, 5.9 s in the receiver, 0.9 s on the rest
  (2026-11-19).
- A half-duplex front end can't hear its own `tx`: the receiver stops while it transmits. Use a second board.
- The source renders at the platform's rate for it (`sig_rate`): on rdofradio about 48 kS/s (the stream's rate
  divided, 864 kS/s by 18), each sample spread over the stream's linearly (`rdof_sdrmodem_signal_rate`); a 1 kHz
  tone's deviation is then within 5.4 Hz of the curve. Rendered at 864 kS/s it took most of a Pluto core, and the
  receiver lost samples. A PlutoSDR hears its own `tx` (full duplex): `rx` on the same frequency works there.

FM `tx` fields: `dev_hz` (2500: the program at level 1), `ctcss` (Hz) or `dcs` (`"023N"`, `"023I"`: octal, normal
or inverted), `sub_dev_hz` (0.2 of `dev_hz`), `sub_end_s` (the CTCSS reverse burst, 0.15; the DCS turn-off code,
0.18), `preemph_us`, `lead_s` and `tail_s` (carrier and subaudio before and after the program, 0.25), `repeat`,
`seed` (noise), `pcm` (`{"rate", "samples"}`: the input), and `program`, a list of segments, each with `kind`, `s`
(seconds) and `level` (0-1 of `dev_hz`):

| kind | fields |
|---|---|
| `tone` | `hz`: a number, or a list (up to 4 tones summed) |
| `sweep` | `hz`: `[from, to]`, `log` |
| `dtmf` | `digits`, `s` a digit (0.1), `gap_s` (0.05) |
| `fsk` | `text` or `hex`, `bits` (all), `baud` (1200), `hz` `[mark, space]` (Bell 202's 1200, 2200), `nrzi`, `lsb`: AFSK, audio on the FM |
| `noise`, `silence` | |
| `pcm` | where the input goes (with `pcm` and no program, the program is the input) |

`done` adds `dev_hz`, `peak_hz`, `seconds`, `ctcss` or `dcs` with `sub_dev_hz`, `pcm_samples` and `underruns`. On
the W12 the LR2021 sends deviation as int8 samples at 32 Hz a count: a source that peaks over 4064 Hz is refused.

FM `rx` fields: `streams` (`"audio"`, `"disc"` or both: the filtered audio, about 16 kS/s, 300 Hz to 3 kHz with the
CTCSS tone notched; the raw discriminator at the channel's rate), `audio_full_hz` (5000), `block_s` (0.1, a record
each), `deemph_us` (0; 750 for TIA-603), `nominal_dev_hz` (for ratios), `spectrum_hz` (0: no spectrum bins in the
summary). A record is `{"block": {"t", "carrier", "power_dbfs", "env_min", "env_max", "cfo_hz", "dev_pos_hz",
"dev_neg_hz", "audio_rms_hz", "sub_rms_hz"}}`. The summary: `carrier_s`, `power_dbfs` (mean, min, max),
`noise_dbfs`, `envelope` (mean, `am_pct`), `cfo_hz` (mean, min, max), `deviation` (`pos_hz`, `neg_hz`, `rms_hz`),
`audio` (`rms_hz`, peaks, `rms_db`), `tone` (the strongest: `hz`, `dev_hz`, `sinad_db`, `thd_pct`), `peaks`, and
`sub`: `{"kind": "ctcss", "hz", "nominal_hz", "dev_hz", "reverse_burst_t"}`, `{"kind": "dcs", "code", "aliases",
"words", "dev_hz", "turnoff"}` or `{"kind": "none"}`. The CTCSS tone is the standard tone most quarter-second windows
were nearest; `hz` and `dev_hz` are those windows' mean only, so a turn-off tone after it (55 Hz on some radios) or a
window across the change doesn't pull them.

With `"dtmf": true` FM `rx` decodes DTMF digits in the filtered audio, as the bench analyzer does: 40 ms Hann
windows every 5 ms, the eight Q.23 tones by Goertzel; a window holds a digit when its row and column tones stand 10
dB over the other six and hold 60 % of its power, and a run of 30 ms or more is a digit. Each digit is a record as
it ends, `{"dtmf": {"digit", "t0", "t1", "s", "dev_hz", "twist_db"}}`: its span in s from the stream's start (the
blocks' `t`), its peak deviation and its twist (the column tone over the row's, dB, on the carrier: with no
`deemph_us`), each the median over the run. The summary adds `dtmf`: `{"digits": "159#", "runs": [...]}` (64 digits
at most). About 1 M multiplies a second at the audio's rate.

With `"tones": true` FM `rx` times steady tones (tone bursts, roger beeps, CW) in the filtered audio, 300-3000 Hz: 20 ms
Hann windows every 5 ms at 8-16 kS/s, a window holding a tone when one peak has half the band's energy. Windows of one
pitch (within 40 Hz) are a piece, its edges where the peak's power crosses a quarter of the piece's median. Pieces of one
pitch less than 50 ms apart are one run; a piece of another pitch ends it if it lasts 15 ms or more. A run of 40 ms or
more is a record as it ends, `{"tone_run": {"hz", "t0", "t1", "s", "dev_hz"}}`: its pitch, its span in s from the stream's
start (the blocks' `t`, as a digit's) and its peak deviation. The summary adds `tones`: `{"count": N, "runs": [...]}`
(about 60 runs at most; `count` is all of them). Speech can make runs too. Float only.

With `"aprs": true` FM `rx` decodes Bell 202 AFSK (1200 baud, mark 1200 Hz, space 2200 Hz) and AX.25 frames in the
filtered audio, as the bench analyzer does: each tone mixed to 0 Hz and averaged over a bit, the decision mark less g
times space for seven weights g (for twist), each with its bit clock, NRZI, HDLC flags and unstuffing, the X.25 FCS;
a frame two weights decode counts once. Each frame with a good FCS is a record, `{"aprs": {"tnc2", "src", "dst",
"digis", "control", "pid", "info", "fcs_ok", "t0", "t1", "txdelay_flags", "txdelay_ms", "decision_gain",
"peak_dev_hz", "max_dev_hz", "rms_dev_hz", "mark_dev_hz", "space_dev_hz", "twist_db", "mark_hz", "space_hz"}}`:
`t0`, `t1` its first and last bit (s, as the blocks' `t`), the flags back to back before it, the deviation over the
flags and the frame (peak the 99.9th percentile of the audio), each tone's level (the median at the centers of bits
inside a run of one tone) and frequency (its phase's drift along those runs), the twist mark over space (dB, on the
carrier: with no `deemph_us`). The summary adds `aprs`: `{"frames", "fcs_bad"}` (`fcs_bad`: frames between flags,
whole octets, whose FCS failed, counted by the weight-1 decoder only). About 300 KB of buffers (4 s of audio and
each decoder's bits).

AM is double sideband with a full carrier (airband voice; ACARS's MSK is an `fsk` segment, `baud` 2400, `hz` [1200,
2400]). The source renders complex baseband, so a front end that sends frequency must also take polar I/Q
(`rdof_fe_caps_t.tx_polar`, the W12: lr2021-iq.md R3.22-R3.27), else `tx` is refused; an I/Q front end (a PlutoSDR)
takes it as it takes DMR.

AM `tx` fields: `depth` (0.3: the modulation at the program's level 1, so 1 kHz at 30%, the receiver sensitivity
test's signal), `offset_hz` (0: the carrier from `freq`, -10000 to 10000, for an offset-carrier test), `lead_s` and
`tail_s` (bare carrier before and after the program, 0.25), `repeat`, `seed`, `pcm` and `program`, FM's segments with
`level` 0-1 of `depth`. The envelope is `(1 + depth a) / (1 + depth)`, `a` the program clamped to ±1 (never past
100%): the peak at the transmitter's full power, the carrier `20 log10(1 + depth)` dB under it. With no program it
sends the lead and tail alone, half a second of carrier. `done` adds `depth`, `carrier_db` (the carrier against the
peak), `offset_hz`, `seconds`, `pcm_samples` and `underruns`.

AM `rx` fields: `streams` (`"audio"`, `"env"` or both: the audio, about 16 kS/s, band-passed `audio_lo_hz` to
`audio_hi_hz` (300 and 3000; 50 to 6000), in units of modulation, 1.0 being 100% and `audio_full` (1.0) int16's full
scale; the raw envelope `|x|` at the channel's rate, full scale 1.0), `block_s` (0.1), `nominal_depth` (for
`rms_db`), `spectrum_hz`. The modulation is the envelope over the carrier's level less 1, the level tracked over 0.2
s once the first 30 ms of carrier have set it; the first 60 ms after a key-up aren't measured. A record is
`{"block": {"t", "carrier", "power_dbfs", "carrier_dbfs", "cfo_hz", "depth_pos_pct", "depth_neg_pct",
"audio_rms_pct", "fm_rms_hz"}}`. The summary: `carrier_s`, `power_dbfs` (mean, min, max), `noise_dbfs`,
`carrier_dbfs` (the carrier unmodulated), `cfo_hz` (mean, min, max), `depth` (`pos_pct`, `neg_pct`, `rms_pct`: the
5 kHz band's peaks each way and rms), `audio` (`rms_pct`, `pos_pct`, `neg_pct`, `rms_db`, `tone`: `{"hz",
"depth_pct", "sinad_db", "thd_pct"}` or null, `peaks`: `[{"hz", "depth_pct"}]`), `fm` (`rms_hz`, `pos_hz`, `neg_hz`:
the residual FM on the carrier, a transmitter's AM-to-PM) and `spectrum` when asked. Lead and tail carrier count in
the averages (the rms and the tone's depth and SINAD): for a tone's figures send `lead_s` and `tail_s` 0, or read the
blocks.

4FSK (`fsk4`) sends raw symbols: any 4-level FSK air interface (P25 phase 1's C4FM, DMR, NXDN, dPMR), framed by
the client. The symbols are dibits packed 4 to a byte, the first in bits 7-6; 01 is +3, 00 +1, 10 -1, 11 -3 (the
mapping P25 and DMR share), a symbol `a` being `a dev_hz / 3` of deviation at its center. The pulse `shape`:

| shape | pulse | exact at the symbol centers behind |
|---|---|---|
| `c4fm` | raised cosine (roll-off 0.2) times `pi f T / sin(pi f T)`: P25 phase 1's C4FM modulator | a one-symbol integrate-and-dump |
| `rrc` | square-root raised cosine, roll-off 0.2 | the matched RRC (DMR, dPMR, M17) |
| `rc` | raised cosine, roll-off 0.2 | nothing (the discriminator itself) |
| `nrz` | a rectangle one symbol long | nothing |
| `gauss` | a one-symbol rectangle through a Gaussian of bandwidth-time `bt` (GMSK's) | nothing (not exact: Gaussian ISI) |
| `nxdn` | square-root raised cosine (roll-off 0.2) times `sin(pi f T) / (pi f T)`: NXDN's transmit filter (TS 1-A 3.4) | the RRC times `pi f T / sin(pi f T)`, NXDN's receive filter (TS 1-A 3.5) |

`rolloff` (0.2; 0.05-1) is the raised cosine's in `c4fm`, `rrc`, `rc` and `nxdn`; `bt` (0.5; 0.2-1) the Gaussian's. `bits`
(2; 1 by default with `gauss`) is the bits a symbol: 2 are the dibits above; 1 is two levels, 8 symbols a byte, the
first in bit 7, 1 being +`dev_hz` and 0 -`dev_hz`. `invert` flips the deviation's sign. The air interfaces the
bench's radios may run, as `fsk4` fields:

| Air interface | Fields |
|---|---|
| P25 phase 1 (C4FM) | `shape` `c4fm`, `dev_hz` 1800 (the defaults) |
| DMR | `shape` `rrc`, `dev_hz` 1944 |
| NXDN (4800 baud) | `shape` `nxdn`, `dev_hz` 2400 |
| NXDN (2400 baud) | `shape` `nxdn`, `baud` 2400, `dev_hz` 1050 |
| M17 | `shape` `rrc`, `rolloff` 0.5, `dev_hz` 2400 |
| D-STAR (GMSK) | `shape` `gauss`, `bt` 0.5, `bits` 1, `dev_hz` 1200 (the `gauss` defaults) |
| dPMR | `shape` `rrc`, `baud` 2400, `dev_hz` 1050 |
| YSF | `shape` `rrc`, `dev_hz` 2700; `rx` `sync` `D471C9634D` (checked both ways with a commercial portable on a Pluto, 2026-12-14) |

NXDN sent as `rrc` (the unshaped pulse) still works, but behind NXDN's receive filter it carries intersymbol
interference (about 11% EVM, against 1.5% for `nxdn`): a stress test, not what a radio sends.

The pulse is a table over 16 symbols either side for `rrc` and `nxdn`, 12 for `c4fm` and `rc`, 4 for `gauss` (cut at 8, an
RRC's tails put about 45 Hz of intersymbol interference on DMR's levels), from the shape's spectrum, scaled to exactly 1 at the center
behind its receive filter. Rendered at 48 kS/s, the levels behind that filter come out within 1 Hz (`c4fm`, `rc`,
`nrz`), 6 Hz (`rrc`, the 16-symbol cut) and 8 Hz (`nxdn` at 2400 Hz, the same cut; its tails are as long as the
RRC's).

`fsk4` `tx` fields: the symbols, either `hex` (the bytes in the request) or `symbols` (how many) with the bytes after
the request line (`ceil(symbols / 4)`; `symbols` also trims `hex`), `baud` (4800; 600-9600), `shape` (`c4fm`),
`dev_hz` (1800; 1944 with `rrc`, 2400 with `nxdn`, 1200 with `gauss`), `rolloff`, `bt`, `bits`, `invert` (above), `dev_scale_pct` (100), `offset_hz` (0: the carrier from `freq`), `clip_hz` (0: none;
the deviation's limit), `repeat` (1), `gap_s` (0: the plays back to back in one keying; else each play its own keying,
this far apart, carrier off between), `lead_s` and `tail_s` (bare carrier before and after, 0.01; each with a 2 ms
raised-cosine ramp of the envelope ahead of it). Symbols that haven't come in by key-up hold the carrier off (keyed)
for up to 2 s; any still missing go as 0 (`symbols_short`). `done` adds `shape`, `rolloff`, `bt`, `bits`, `baud`, `dev_hz` (scaled),
`peak_hz`, `offset_hz`, `symbols`, `repeat`, `bursts`, `seconds`, `symbols_in`, `symbols_short`, `wait_s`, `clip_hz`
and `clipped` (samples cut to it).

The peak (`peak_hz`, which a front end sending frequency checks against its limit) is the symbols' own when they
come in the request (8192 at most), else the worst any symbols could reach, capped at `clip_hz`. C4FM's overshoot is
large: at 1800 Hz random symbols reach about 4400 Hz and the worst about 4600, over a W12's 4064 Hz, so a streamed
C4FM job on a W12 needs `clip_hz` 4064 (the report counts the samples cut; rare on real traffic).

Open-ended (`stream: true`): the symbols come after the request line for as long as the client sends them, up to
`seconds` (required: the keying's ceiling, plus 2 s for the first symbols, within the platform's `max_key_s`). The
gateway holds `ahead_s` of them (0.25) and reads no more, so it paces the client; key-up waits (carrier off) until
that much is in, the stream ends or 2 s pass. When it runs dry, `idle_hex` (bytes, up to 4096) plays whole from its
start, or level 0 without it, and a `{"underrun":{"n","k","t","fill"}}` record goes out (n so far, the symbol and its
time from the first, `idle` or `zero`); the client's symbols resume after it. The client ends the stream with a
half-close (shutdown of its sending side): what came plays, the keying ends and `done` follows on the same
connection. A close cancels as for any job. `done` adds `stream`, `ahead_bytes`, `symbols` (played), `symbols_in`,
`underruns`, `idle_symbols` and `zero_symbols`. `repeat`, `gap_s`, `hex` and `symbols` don't apply. For any mode with
input after the request, a half-close is the input's end (FM's PCM: what's missing plays as silence).

A W12 sends a key-up longer than 1.35 s in runs, and each seam between them costs about one symbol at 4800 baud
(lr2021-iq.md R3.62; 3-4 symbol errors in 31 104), with no timing step.

A W12 loses about the first 30 ms of each keying (measured 2026-11-16 on a Pluto: the carrier showed 28-30 ms into a
40-50 ms `lead_s`), so a burst whose sync is at its start needs `lead_s` 0.04 or more there.

On an MMDVM modem (rdofradio `--mmdvm`, built with `RDOF_MEAS` `full`), `fsk4` takes `air`: `ysf`, `p25` or `nxdn` (`signal_modes.tx_air`), and
`hex` is whole frames of that air back to back, sync included. The modem shapes, deviates and times them itself, as
its own YSF, P25 or NXDN mode sends them:

- YSF: 120 bytes a frame from the sync `d471c9634d`, 100 ms each.
- NXDN: 48 bytes from `cdf59`, 80 ms each (4800 bit/s, 6.25 kHz: the modem sends no other NXDN).
- P25: from `5575f5ff77ff`, each frame as long as its NID's DUID says: HDU 99 bytes (sent as the modem's header),
  LDU1 and LDU2 216, TDU 18, TDULC 54, TSDU 45; no PDU.

`repeat` (1-10000) plays them that many times back to back in one key-up; `max_s` as for any `tx`; `power` and
`power_dbm` as for a DMR job. `lead_s` and `tail_s` are taken and ignored: the modem keys up on its own (its
preamble, then `tx_delay`). Refused before anything keys: any of `shape`, `baud`, `dev_hz`, `rolloff`, `bt`,
`bits`, `invert`, `dev_scale_pct`, `offset_hz`, `clip_hz`, `gap_s`, `symbols`, `stream`, `carriers`, `idle_hex`
(`unsupported`: the modem does its own); `fsk4` with no `air` (`unsupported`); hex that isn't whole frames of the air
(`bad_request`, naming the frame and its byte offset); more than the modem's player holds (about 120 KB of frames).
The frames go to the modem as they're due, each one 200 ms before the one ahead of it starts on the air, so its
queue never runs dry. `done` adds `air`, `bytes` and `repeat`, once the modem says it has unkeyed (3 s past the
frames' air time at most): an MMDVM_HS puts its first YSF sync about 600 ms after its carrier comes up.

```
{"op":"tx","mode":"fsk4","air":"ysf","freq":461.0375,"repeat":4,"hex":"d471c9634d..."}
```

`fsk4` `rx` measures a radio's 4FSK and gives back its symbols. The discriminator goes through a receive filter
(`filter`: `iad`, a one-symbol integrate-and-dump; `rrc`, the matched RRC of `rolloff` (0.2); `nxdn`, NXDN's, the RRC
times `pi f T / sin(pi f T)`; both cut at 4 symbols either side; `none`; by default the one `shape` (`c4fm`) is exact
behind: `c4fm` `iad`, `rrc` `rrc`, `nxdn` `nxdn`, else `none`). It
slices four levels: two-level (`bits` 1) signals aren't sliced. A squelch on the power in
1 ms blocks finds each keying (it ends after 3 blocks under). While the carrier is up the receiver looks for `sync`
(the client's dibits as hex, packed as for `tx`; `sync_len` symbols of it, 8-64, all by default): the Pearson
correlation of symbol-spaced samples with the pattern, at least `sync_min` (0.9), its peak placed to a fraction of a
sample. A sync sets the symbol timing and fits the carrier offset and the level unit from its own symbols; each later
one re-anchors both, so a frame-repeated sync (P25, NXDN, DMR) keeps the clocks' difference from building up.
Data can match a short sync (NXDN's 10 symbols near 0.9), and a sync found in the middle of a frame would re-anchor on
the wrong symbols, so once a keying has one, a later sync must earn it. With `frame` (the sync's period in symbols:
NXDN 192 at either baud; 0, the default, none) it falls a whole number of frames after the last one taken, up to 8,
within 2 symbols; after 8 frames with none, anywhere. Otherwise its correlation is within 0.05 of the keying's recent
syncs (a running mean that a weaker sync pulls down slowly, so a fading signal's syncs are taken again after a few). A
sync not taken gives no record; the keying's `syncs_skipped` counts them.
Without `sync` nothing is sliced: only the keying records come. Other fields: `baud` (4800; 600-9600), `shape`,
`filter`, `sync_min`, `frame`, `squelch_dbfs`, `squelch_over_db`, `bw`, `streams` (`disc`, `filt`: the raw and filtered discriminator, Hz,
full scale at half the rate).

Records, `t` in seconds from the stream's start (the header's `t0` is its UTC):

- `{"sync": {"t", "k", "corr", "cfo_hz", "dev_hz"}}`: a sync found; `k` its first symbol's index from the keying's
  first sync, `dev_hz` the outer level's deviation from its fit.
- `{"dibits": {"t", "k", "n", "hex"}}`: the symbols sliced, from the first sync on, packed as for `tx` (the last byte
  padded with zeros); `t` and `k` are the first one's. 1024 a record, and what's left when the carrier drops: a burst's
  dibits come in one record a few ms after its end (the squelch's 3 ms and a block). Symbols run to the end of the
  carrier, its bare tail included; the client knows its frames' lengths.
- `{"keying": {...}}` when the carrier drops: `t_on`, `t_off`, `s`, `power_dbfs`, `sync_ms` (carrier to the first
  sync; null without one), `syncs`, `syncs_skipped`, `symbols`, `cfo_hz`, `dev_hz` (half the outer levels' spread), `levels_hz` (each
  level's mean from the carrier, -3 -1 +1 +3), `sd_hz`, `counts`, `evm_pct` (RMS error from the ideal levels, of the
  outer level), `baud_err_ppm` (the radio's symbol clock against the receiver's, from the first and last sync; null
  with one), `filter`, `baud`. A bare carrier at the end (8 or more symbols within half a unit of the center, then up
  to 4 more as it dies) stays out of the level statistics. Blips under 5 ms with no sync give no record.

The summary: `baud`, `filter`, `sync_len`, `squelch_dbfs`, `keyings`, `syncs`, `syncs_skipped`, `symbols`, `carrier` (up at the end),
`dropped` (records lost to a full queue).

I/Q (`iq`, transmit only) sends the client's complex baseband: cs16 (int16 I, then Q, little-endian; full scale
32767) at the job's `rate`, baseband 0 Hz on `freq`. Nothing in it is a mode's: any modulation, any number of
carriers in one keying, rendered by the client. For carriers of a mode the bench has, `carriers` as objects (below)
sends only their data. A board that sends frequency, not I/Q (a W12), doesn't list it.

- Fields: `rate` (required: the transmit stream's rate divided by a whole number; `info`'s window gives it as
  `tx_fs`, 192000 on a Pluto with its FPGA upconverter), `seconds` (required: the keying's ceiling, plus 2 s for
  the first samples), `ahead_s` (0.25, 0.02-10), `stream` (always true), and `carriers`: every carrier in the
  samples, MHz (`freq` may be one). Each must be a transmit frequency of this bench and is claimed for the job as
  `freq` is; the transmitter is placed so that the span from the lowest to the highest, 6.25 kHz either side, fits
  in its reach, `info`'s `tx_reach_hz` either side (a Pluto's LO moves to the span's center when it has to). With
  the upconverter the reach is a sixth of the stream's rate: 32 kHz at 192 kS/s, carriers up to about 50 kHz apart;
  16 kHz at 96 kS/s (the stream a 768 kS/s window gets), about 20 kHz apart. Without it, 0.4 of the rate less 12.5
  kHz: 295 kHz at 768 kS/s. A span past it is `refused` when the job comes in.
- The samples stream as `fsk4`'s do: the gateway holds `ahead_s` of them, key-up waits for that much, the end of
  the stream, or 2 s; a half-close ends it. When it runs dry it sends zeros and a `{"underrun":{"n","sample","t"}}`
  record. Samples past unit magnitude are cut to it (`clipped`).
- `done` adds `rate`, `stream`, `ahead_bytes`, `samples` (played, zeros included), `samples_in`, `underruns`,
  `zero_samples`, `wait_s`, `peak` (the largest magnitude, full scale 1) and `clipped`.
- The client's rate costs the transmitting thread a mix and a linear interpolation per stream sample, nothing more.

Several carriers of one mode (any mode that transmits but `iq`; Rust builds on a transmitter that sends I/Q, as a
Pluto, else `unsupported`): `carriers` as objects, each a carrier's job. A trunked system's control channel and
a voice channel (P25, DMR Tier III) from one SDR, the voice keying when the grant goes out:

```json
{"op":"tx","mode":"fsk4","freq":438.5,"repeat":40,"carriers":[
  {"freq":438.5,"hex":"<the control channel's frames>"},
  {"freq":438.55,"hex":"<the voice frames>","start_s":0.36,"repeat":10}]}
```

- Each object has `freq` (MHz), `start_s` (0: when it keys, from the job's key-up), `level` (its share of full
  scale, 1/N by default; the levels add to 1 at most) and any of the mode's fields; the job's own fields are every
  carrier's defaults. Each carrier's data is in the request (`hex`): a carrier can't take input after it.
- `freq` is the baseband's 0 Hz and is claimed with the carriers (make it one of them). Each carrier is checked,
  claimed and reached as `iq`'s are: the same span rule (on a Pluto, carriers up to about 50 kHz apart).
- The gateway renders each carrier as the mode does alone (at the platform's rate, 48 kS/s on rdofradio), spreads
  it linearly over the mix's samples and mixes it to its offset; the sum is spread linearly over the transmit
  stream's samples (`tx_fs`): one keying, as long as the longest carrier (`seconds`). The mix runs at a whole
  fraction of `tx_fs` at least six times the farthest carrier's edge (its offset plus 6.25 kHz), so each spread's
  images stay under about -28 dB. The offsets are taken from the carriers' center when that allows a lower rate (the
  sum is then turned back by the center's offset at the full rate), so the rate follows the site's width, not where
  `freq` is: on a Pluto without its upconverter (768 kS/s), 192 kS/s for a site up to 51.5 kHz wide (four carriers
  12.5 kHz apart, or a CC 37.5 kHz off two voice channels), 384 kS/s up to 115 kHz. Mixing at the full rate fits two
  carriers and not three; four at 384 kS/s aren't measured yet. A carrier that has ended, or hasn't started, is
  silent.
- The `tx` header's `carriers` lists the frequencies; `done` adds `mix_rate`, `mix_center_hz` (0: mixed about
  `freq`) and `"carriers":[{"freq","start_s","level", the mode's report}, ...]`.
- A Pluto's TX LO is kept clear of the span: its leakage 12.5 kHz or more outside it and off every channel the
  Pluto receives, and the span's I/Q image (mirrored about the LO, so beyond it, never on a carrier) off them too.
  It stays where it is when that holds, else moves 25 kHz under the span's lowest edge, else 25 kHz over its
  highest, then 12.5 kHz further out each way in turn, to the first clear place in reach; on a 12.5 kHz grid it
  then sits between two channels. Nothing in
  reach clear: the span's center, as before. A lone `p25` channel counts as a span too (its channel's width).

P25 (`p25`, transmit only; Rust builds with `RDOF_MEAS` `full`, section 14.12, on a transmitter that sends I/Q, as a Pluto) is one channel of a P25
trunked site, built by the gateway from the public TIA-102 documents: `chan` `"cc"`, a Phase 1 control channel
(C4FM, triple-TSBK OSPs); `"fdma"`, a Phase 1 voice channel (C4FM: HDU, LDU1/LDU2, TDULC, keyed only for a call);
`"tdma"`, a Phase 2 voice channel (H-DQPSK, 2 slots, always keyed: MAC_PTT, MAC_ACTIVE on the SACCH, 4V/2V voice,
MAC_END_PTT, MAC_IDLE between). A whole site is one job with `carriers`, each carrier its `chan`, the job's `calls`
seen by all of them:

```json
{"op":"tx","mode":"p25","freq":461.0625,"power_dbm":0,"calls":[
  {"freq":461.05,"tg":101,"phase":1,"start_s":1,"s":4},
  {"freq":461.075,"tg":201,"slot":0,"start_s":2,"s":4},
  {"freq":461.075,"tg":202,"slot":1,"start_s":3,"s":4}],
 "carriers":[{"freq":461.0375,"chan":"cc"},{"freq":461.05,"chan":"fdma"},{"freq":461.0625,"chan":"fdma"},
  {"freq":461.075,"chan":"tdma"},{"freq":461.0875,"chan":"tdma"}]}
```

- Site fields: `freq` (the channel's own, MHz), `nac` (0x293), `wacn` (0xBEE00), `sysid` (0x2A1), `seconds` (the
  last call's end plus 1 s; 10 with no calls).
- `calls` (16 at most): `freq` (MHz, its voice channel), `tg`, `src` (1), `slot` (0 or 1, Phase 2), `start_s` (the
  grant, from key-up), `s` (the voice's length, 3), `phase` (2; 1 for an FDMA channel). The control channel grants
  each at `start_s` (GRP_V_CH_GRANT three times, then GRP_V_CH_GRANT_UPDT while it lasts); the voice channel whose
  `freq` and `chan` match carries it 0.25 s later. A call on no carrier's frequency is granted and not carried.
- `cc`: `base_mhz` (the lowest of its and the calls' frequencies), `spacing_khz` (12.5), `tx_offset_mhz` (0): two
  channel identifiers on that grid, 1 (TDMA, 2 slots) and 2 (FDMA), broadcast in IDEN_UP_TDMA and IDEN_UP_VU
  beside NET_STS_BCST and RFSS_STS_BCST; `rfss` (1), `site` (1), `lra` (0), `ssc` (0x70); `tsbks`: the client's,
  `[{"at_s", "count" (1), "hex": the TSBK's first 10 octets}]` (the CRC is added), sent first when due. A frequency
  off the grid is a `bad_request`.
- Voice: `voice` `"silence"` (Phase 2: the half-rate silence frame; Phase 1: zero vectors, as the standard has no
  silence frame) or `"pattern"` (frame k: b0 = k mod 120 half rate, which plays as near-silence (gain 0), u0 = k mod 4096 full rate, every other vector 0;
  k counts the carrier's voice frames from 0, across its calls, and a TDMA carrier's slots each from 0), or `voice_u`, up to
  16 frames cycled, each its vectors (4 half rate u0-u3, 8 full rate u0-u7); in a site, on the carrier's object
  (a job's reaches every carrier, and the widths differ). No vocoder. A Phase 2 call may carry its own speech:
  `ambe_hex`, DMR AMBE+2 channel frames (9 bytes each, hex), played in order on its slot and looped to its end.
  DMR and Phase 2 share the half-rate parameters: each frame's Golay codes are decoded to its 49 bits, then u0-u3
  (12, 12, 11, 14 bits). A Phase 1 call takes `imbe_hex` the same way: IMBE frames of 11 bytes, the 88 bits u0-u7 (12, 12,
  12, 12, 11, 11, 11, 7) first bit first, no FEC. Each on a call of the other phase is a `bad_request`. Both ride in
  the request line (at most 196608 bytes: about 10000 AMBE or 8000 IMBE frames in all).
- `tdma`: `scramble` (true; MAC_END_PTT is always clear), `seed` (the 44-bit scrambler seed; WACN, SysID and NAC by
  default), `mac`: the client's MAC PDUs, `[{"at_s", "slot", "sacch" (false), "scrambled", "hex": 21 octets}]`
  (the CRC-12 is added; a FACCH burst, `sacch` false, is an S-OEMI with its sync and carries the first 18, a SACCH
  burst an I-OEMI with all 21), each on its slot's next burst with no voice from `at_s`; `records` `"sf"`: a record a
  superframe, `{"sf":{"n","t","slots":[{"s","isch" ("i" or "s"),"duid","mac","vf","scr","inj"}]}}` (one carrier jobs
  only: a carrier's records aren't passed on).
- `done` adds `chan`, `nac`, `baud`, `symbols`, `calls` (carried, or granted on `cc`), `peak`, and `cc`: `osps`,
  `tsbks` (`broadcast`, `grants`, `updates`, `client`); `fdma`: `hdu`, `ldu1`, `ldu2`, `tdulc`, `voice_frames`,
  `imbe_frames` (the calls' own frames it holds), `call_frames`: each call that went on air, `[tg, src, k0, frames]`
  (k0: the carrier's frame count at its first frame, so its frames are k0 to k0 + frames - 1 for `"pattern"`), as
  many as fit the report; `tdma`: `slots`, `voice_frames` (each slot's), `scramble`, `seed`, `records_dropped`,
  `ambe_frames` (the calls' own frames it holds).
- Each channel renders at the platform's rate: C4FM through the raised cosine and shaping filters (the deviation
  over a symbol is its level times 600 Hz), H-DQPSK's held phasor through H(f) = (1 + cos(pi f / 7200)) / 2, peak
  about 0.93. Measured 2026-12-10 on a Pluto: a five-carrier site (CC, two FDMA, two TDMA at 12.5 kHz steps), the
  CC heard by an RTL-SDR with every frame sync (110 of 110), levels within 2% of 600 and 1800 Hz, EVM 9%; a cc + tdma
  site into a handheld's Phase 2 receiver, 1002 voice frames, none bad, with the CC 62.5 kHz away. With the CC 12.5
  kHz away the receiver lost lock 26 times in 91 bursts. The TX LO was then at the span's center, its leakage 6.25 kHz
  from each carrier, on both channels' edges (with the CC 62.5 kHz away, the two carriers were each other's I/Q image
  and decoded cleanly). The LO is now placed beside the span (below). With it there (2026-12-10), the same handheld
  still lost bursts on a TDMA carrier with neighbors 12.5-25 kHz away, while the transmitter measured clean:
  - What's sent (`test_site_acp`, 16384-point Blackman spectra of the 768 kS/s output): a C4FM channel alone puts
    -45 to -47 dBc into a 12 kHz window 12.5 kHz away (its own skirt: 99 % of it within 7.4 kHz, -75 dB by 10 kHz) and
    -108 dBc 25 kHz away; H-DQPSK -69 and -127 dBc. A mixed site's empty channels read -55 to -58 dBc (the 48 to
    192 kS/s interpolation's images, 48 kHz from each carrier).
  - On air, a Pluto at 7 dBm with cc, fdma, tdma at 12.5 kHz steps (425.05-425.075) and the next channel empty, an
    RTL-SDR beside it at gain 10: nothing over its floor in the empty channel or any other, -31 dBc of one carrier
    (the RTL's 8 bits are the limit), with the levels at 1/N and at 0.1-0.15 each. A third-order product strong
    enough to break H-DQPSK (about -20 dBc) would show.
  The handheld then showed it (425.1, 20 s calls): a C4FM carrier 12.5 kHz below the TDMA one cost 15-30 RS
  failures; the same carrier 12.5 kHz above, a TDMA neighbor, or only an intermod product on the channel cost 0-3.
  The receiver's passband or image is lopsided, not the site. A layout keeps C4FM off 12.5 kHz below a TDMA carrier.

Measured 2026-11-16, a W12 (power 128) to a Pluto 2 m away at -30 dBFS: C4FM and RRC at 4800 baud, 3072 random symbols
each, 0 errors (C4FM behind `iad` +-1792 / +-599 Hz, EVM 5%); 2400 baud RRC at 1050 Hz with a 10-symbol sync in 80 ms
bursts, 0 errors, EVM 4%.

Examples, one per air interface. The client builds the frames (sync, headers, FEC); `hex` is them as dibits packed 4
to a byte (D-STAR's: bits, 8 to a byte). Each `tx` here is one line on the bench connection; `rfgbench.py tx fsk4`
takes the same fields as options (`--dibits FILE`, `--shape`, `--dev`, `--rolloff`, `--bits`, `--repeat` ...).

```json
{"op":"tx","mode":"fsk4","freq":438.5,"hex":"5575f5ff77ff..."}
{"op":"tx","mode":"fsk4","freq":438.5,"shape":"rrc","dev_hz":1944,"lead_s":0.04,"hex":"..."}
{"op":"tx","mode":"fsk4","freq":438.5,"shape":"nxdn","dev_hz":2400,"hex":"..."}
{"op":"tx","mode":"fsk4","freq":438.5,"shape":"nxdn","baud":2400,"dev_hz":1050,"hex":"..."}
{"op":"tx","mode":"fsk4","freq":438.5,"shape":"rrc","baud":2400,"dev_hz":1050,"hex":"..."}
{"op":"tx","mode":"fsk4","freq":438.5,"shape":"rrc","rolloff":0.5,"dev_hz":2400,"hex":"..."}
{"op":"tx","mode":"fsk4","freq":438.5,"shape":"gauss","hex":"..."}
```

In order: P25 phase 1 (C4FM: the defaults), DMR (a burst's sync near its start: `lead_s` for a W12's key-up), NXDN
at 4800 baud, NXDN at 2400 baud, dPMR, M17, D-STAR (GMSK: `gauss` sends one bit a symbol at 1200 Hz). A DMR
burst the gateway can build itself goes through the `dmr` mode instead; `fsk4` is for frames it doesn't know.

The matching `rx`, the radio's frames back as dibits from each `sync` (the air interface's sync pattern, as hex):

```json
{"op":"rx","mode":"fsk4","freq":438.5,"seconds":10,"sync":"5575f5ff77ff"}
{"op":"rx","mode":"fsk4","freq":438.5,"seconds":10,"shape":"rrc","sync":"<the DMR sync, 48 bits>"}
{"op":"rx","mode":"fsk4","freq":438.5,"seconds":10,"shape":"nxdn","baud":2400,"sync":"cdf59","sync_len":10,"frame":192}
{"op":"rx","mode":"fsk4","freq":438.5,"seconds":10,"shape":"rrc","rolloff":0.5,"sync":"<the M17 sync>"}
```

P25, DMR, NXDN at 2400 baud and M17. NXDN at 4800 baud is the 2400 baud line without `baud`, with its own sync. D-STAR's two levels
aren't sliced (no `rx` for it).

Several carriers in one keying (a Pluto): a trunked site's control channel with a voice channel keyed on a grant.
P25 (C4FM, the defaults), the voice channel starting 0.36 s in, at a lower level:

```json
{"op":"tx","mode":"fsk4","freq":438.5,"repeat":40,"carriers":[
  {"freq":438.5,"hex":"<control channel frames, the grant among them>"},
  {"freq":438.55,"hex":"<voice frames>","start_s":0.36,"level":0.4,"repeat":20}]}
```

DMR Tier III, a TSCC with a traffic channel: the job's `shape` and `dev_hz` are both carriers':

```json
{"op":"tx","mode":"fsk4","freq":438.5,"shape":"rrc","dev_hz":1944,"repeat":50,"carriers":[
  {"freq":438.5,"hex":"<TSCC bursts, the grant among them>"},
  {"freq":438.55,"hex":"<traffic channel bursts>","start_s":0.24,"repeat":30}]}
```

The same from `rfgbench.py`, each carrier's frames in a file of dibits and its own fields after it:

```sh
rfgbench.py --bench HOST tx fsk4 --freq 438.5 --repeat 40 \
    --carrier 438.5:cc.bin --carrier 438.55:voice.bin:start_s=0.36:level=0.4:repeat=20
rfgbench.py --bench HOST tx fsk4 --freq 438.5 --shape rrc --dev 1944 --repeat 50 \
    --carrier 438.5:tscc.bin --carrier 438.55:tch.bin:start_s=0.24:repeat=30
```

`repeat` loops a carrier's frames: a control channel's frames repeat while the voice channel's carrier plays its
call. Each carrier's frames are in the request, so a whole call goes in one job: a request line holds 192 KiB, about
390 000 symbols of `hex` over all the carriers (80 s at 4800 baud) before `repeat`. Two carriers up to about 50 kHz
apart (the Pluto's reach). A radio on each frequency, or one scanning both, hears the whole system.

Checked 2026-11-23, rdofradio on a simulated SDR (2.4 MS/s): two C4FM carriers 50 kHz apart, the second 0.2 s in at
`level` 0.4, through `rfgbench.py tx fsk4 --carrier`: each demodulated from the transmitted samples with 0 of 3072
symbols wrong, outer deviation 1792-1794 Hz. Not yet on the air.

#### Noise

A transmit job can carry noise: complex Gaussian noise, band-limited to `noise_bw` around its center, added to the
job's complex baseband before the transmitter. It tests a receiver's sensitivity, or its decoding against C/N, with
no noise source on the bench. It needs a transmitter that sends complex baseband: rdofradio on an SDR (a Pluto, SoapySDR,
the simulated SDR). `info`'s `features` says `noise`; where it's false (a W12, which sends frequency, and an MMDVM
modem) a job with any noise field is `unsupported`, before anything keys.

- Fields, on `tx` in any mode that transmits and on `run`'s `bench_tx` jobs (`voice`, `csbk`, `data`, `raw`,
  `outbound`: `--noise-bw` and the rest, section 14.3): `noise_bw` (Hz, 1000-50000, at most a quarter of the
  transmit stream's rate; it turns the noise on), and one of `cn_db` (the carrier over the noise in `noise_bw`, -20
  to 80 dB) or `noise_dbm` (the noise's level in `noise_bw`, dBm at the antenna). `noise_offset_hz` (0) puts the
  noise's center that far from `freq`, -200000 to 200000, with or without a carrier there. `noise_seed` (1, a whole
  number up to 2^32 - 1) picks the noise: the same seed, the same samples.
- `power_dbm` stays the carrier's level and is required with noise (a job that names only `power` is refused).
  `noise_dbm` is `power_dbm` less `cn_db`. Both `cn_db` and `noise_dbm` is `bad_request`, as is either one, the
  offset or the seed without `noise_bw`, and a value out of range.
- Levels: the transmitter adds the noise to the carrier's samples and scales the sum so the carrier and the
  noise's 4-sigma peaks stay within full scale (the samples sit `20 log10(1 + 4 sigma)` dB under it, sigma the
  noise's in-band RMS against the carrier, `10^(-cn_db/20)`); the attenuator then takes off that many dB less, so
  the carrier goes out at `power_dbm`. At C/N 20 dB that's 2.9 dB, at 0 dB 14 dB. A `tx` that would need more than
  the transmitter's most ends before `started` (`unavailable`, `can't transmit: ...`, naming the level it would
  need); a `run` job, which has `started` once it has the modem, logs `can't transmit` with the same and exits 1
  before anything keys.
- Reach: the noise needs room around the carrier. A signal mode's span (the source's band, the LO placed for it)
  takes in the noise out to its filter's stop band (`noise_offset_hz` ± 0.7 `noise_bw`), so a span past what the
  transmitter reaches is `refused` as a carrier's would be. A DMR job keeps its LO where the modem put it; one whose
  noise reaches past the modulator's room (on rdofradio, 0.1 of the transmit rate plus 12.5 kHz from the carrier)
  can't transmit, as above.
- The `tx` header and `done` add `noise_bw`, `noise_offset_hz`, `cn_db`, `noise_dbm` and `carrier_dbm` (the levels
  as sent, under `bench.tx.max_dbm`); a `run` job's log has a line with the same. The noise lasts as long as the
  keying: a signal mode's until its source ends, a DMR job's while anything is queued (not between its key-ups).
- The noise is made at about 4 `noise_bw` (the transmit stream's rate divided by a whole number), through a Kaiser
  low-pass (flat to `noise_bw`/2, 60 dB down from 0.7 `noise_bw`), then spread over the stream's samples linearly
  and turned to its place there; its level is set in `noise_bw` with that interpolation counted. The interpolation
  leaves images around multiples of the noise's rate: about 35 dB under the band's density at their peak, about 37
  dB in all under the band's power. Between the band and the first image the floor is over 70 dB down.

The noise mode (`noise`, transmit only, where `features.noise` is true) sends the noise with no carrier: `seconds`
(required, at most 3600), `noise_bw`, `noise_offset_hz`, `noise_seed`, and `power_dbm` (required), the noise's level
in `noise_bw`; `cn_db` and `noise_dbm` are `bad_request` there. The noise alone sits 12 dB under full scale (its
4-sigma peaks at full scale). Its header and `done` give `noise_dbm` and null `cn_db` and `carrier_dbm`.

```json
{"op":"tx","mode":"fm","freq":438.5,"power_dbm":-60,"noise_bw":12500,"cn_db":12,"program":[{"kind":"tone","hz":1000,"s":5}]}
{"op":"tx","mode":"noise","freq":438.5,"power_dbm":-70,"noise_bw":25000,"noise_offset_hz":12500,"seconds":10}
```

```sh
rfgbench.py --bench HOST tx fm --freq 438.5 --power-dbm -60 --noise-bw 12500 --cn-db 12 tone:1000:5
rfgbench.py --bench HOST tx noise --freq 438.5 --power-dbm -70 --noise-bw 25000 --noise-offset 12500 --seconds 10
rfgbench.py --bench HOST run -- bench_tx.py --freq 438.5 --power-dbm -60 --noise-bw 12500 --noise-dbm -75 voice
```

Measured on the host (`rdof_signoise_tests`): C/N as asked within 0.1 dB from -10 to 30 dB, the noise mode 12.00 dB
under full scale (12.04 asked). The cost on an M1 Pro (an assumed 3.2 GHz) is 17-41 Mcycles/s on a 192 kS/s stream
(`--fpga-duc`) and 21-72 Mcycles/s from 864 kS/s to 2.4 MS/s, the most with `noise_bw` 50 kHz at 2.4 MS/s; a
narrower band costs less (the filter runs at about 4 `noise_bw`), the offset nothing. Not yet measured on a Pluto.

### 14.7 Frequency correction

The bench's measurements find radios whose frequency is off, so the gateway takes its own crystal's error out of
everything it reads and sends, to a fraction of a ppm, not to the chip's whole-ppm step. `info`'s window says how:

| field | meaning |
|---|---|
| `ppm` | the crystal's error the gateway uses (positive: fast) |
| `ppm_source` | where it came from: `clock` (the sample clock timed against GNSS or NTP; the best), `afc` (the AFC on received traffic, only with no NTP or GNSS reference: the radios' own errors are in it), `table` (the board's temperature table), `kept` (saved by an earlier run), `setting` (`device.ppm`, rdofradio `--ppm`); absent or `none`: not known |
| `lo_ppm` | what's left of it in the receiver's LO once the chip's correction (whole ppm on the LR2021 and the RTL) took its share |
| `fs_ppm` | what's left in the sample clock: the LR2021 doesn't correct its sample rate (all of `ppm`); an RTL does, to 1/16.8 ppm |
| `ppm_tol` | how far `ppm` may be off, ppm; `null`: not known |
| `ppm_ref` | what it was timed against: netclock's source for `clock` (`pps`, `gnss`, `ntp`, `browser`), `radios` for `afc`; `null`: none |
| `ppm_trusted` | `ppm` is the sample clock's, timed long enough to be used as measured |
| `ppm_held` | held for a measurement: changes wait until it ends (below) |
| `ppm_settled` | the board has warmed: the die temperature its crystal follows has settled. rdofradio: always false (not known) |

While any `capture`, `trigger`, `track`, `rx`, `bursts`, `listen`, `tx` or `run` is open, a board holds its
correction where it is: no new estimate (the clock fit, the table) and no chip move, so a frequency read over
seconds shows no step that isn't the signal's. The clock fit goes on; what it says applies when the last one ends.
A hold lapses after 2 minutes of asking (a stream left open doesn't keep the correction stale for good). rdofradio's
correction is a setting and never moves.

Each report that gives a frequency gives the tolerance at it, `ppm_tol` times the frequency: `freq_tol_hz` in the
`rx`, `trigger` and `capture` headers and `tx`'s `done`, `cfo_tol_hz` on each burst and `cfo_hz.tol` in the bursts'
summary (`null`: not known). It is the gateway's crystal only: a measurement's own noise (a burst's cfo scatters by
tens of Hz) comes on top, and the transmitter's error is what's being measured. A board's `ppm_tol`:

| `ppm_source` | `ppm_tol` |
|---|---|
| `clock`, the fit trusted | twice the fit's standard error (the board's own clock rate's error in it: a PPS's is hundredths of a ppm, NTP's can be tenths) plus what the sample rate moved by over the last 10 minutes (a crystal still warming) |
| `clock`, held while it times afresh | 0.5, or twice the new fit's error if more |
| `afc` | 1.0: the channels agree within it; the radios' own errors are in it. Only on a board with no time reference: with NTP or GNSS the crystal is learned from the sample clock alone |
| `table` | 0.5 |
| `kept` | 1.0 |
| `setting` | not known |

rdofradio's is `--ppm-tol` (not known without it). Its netclock disciplines its time from NTP, not the device's
crystal: the frequency is only as good as `--ppm`.

A carrier truly at f shows at `(f - center (1 + lo_ppm 1e-6)) / (1 + fs_ppm 1e-6)` Hz from the center in the
samples (`rdof_ppm_seen_hz`). What each op does with it:

- `bursts`, `listen`, the HTTP bursts stream: corrected. Each receiver channel is mixed from where a carrier on its
  frequency shows, and `cfo_hz` is the burst's carrier from its true frequency (the AFC's correction less the
  crystal's share), so a radio 150 Hz high says +150 at any crystal error.
- `trigger` and `rx`: corrected the same way (`corr_hz`, `ppm` and `ppm_source` in their headers).
- `track`: corrected, and if the correction changes during the keying, each line follows it (section 14.8).
- `capture`: not corrected. It sends the receiver's samples as they are; the header's `lo_ppm` and `fs_ppm` are
  what's left in them, for the client to take out.
- `tx`, `run`, `bench_repeater` on a W12: the LR2021's carrier is set for the fractional `ppm`. On rdofradio the
  modulator's carrier (DMR and the signal modes) is offset by `f ppm / (1 + ppm)` in the samples.
- rdofradio doesn't measure its crystal: give it `--ppm` (from a reference signal, or the PlutoSDR's measured XO).
  Without it `ppm_source` is absent and nothing is corrected. The AD9361's own `xo_correction` reaches only about
  0.5 ppm, so rdofradio corrects in its samples.
- MMDVM mode (an MMDVM modem as the station): the modem's hardware sets its frequencies; the gateway corrects
  nothing there. Set its offsets (`--rx-offset-hz`, `--tx-offset-hz`) from a measurement.
- The board's receive LO keeps the whole-ppm step; the channels take the fraction (and the sample clock's share),
  so a wideband `WS /iq` stream is off by `lo_ppm` and `fs_ppm` as a capture is.

A source of `afc` means the correction came from radios, so a radio's error measured against it is relative to the
others it heard; `clock` is absolute. `rfgbench.py info` shows the correction, and the client warns on stderr
when the gateway's crystal error isn't known.

### 14.8 Track: a keying's carrier over time

`track` follows a transmitter's carrier through a keying, so a radio's drift (a key-up's settling, a crystal
warming) can be told from the gateway's own. It cuts the channel and arms as `trigger` does (bw 25 kHz by default),
starts at the rise and ends `post_s` (0.5 s, longer than a DMR slot's gap) after the last 1 ms block over half the
threshold, at most `max_s` (30) after the rise. It sends no I/Q: each `interval_ms` (100; 20-2000) of the keying is
one line, from each output's instantaneous frequency (its phase step from the one before) in the blocks over half
the threshold. A line needs `line_ms` on the air: by default a fifth of the interval for `fm` (an interval with
less has no line) and 80 ms for `4fsk` (about 380 symbols), where an interval short of it pools into the next
until it has it, for up to 1 s. One TDMA slot is on the air 27.5 ms in 60, so its 100 ms intervals hold 30-60 ms
each, too few symbols to place four levels: pooled, a line spans about 200 ms.

- `fm` (the default): the mean frequency. The modulation averages out over an interval; a voice's or a tone's
  doesn't always average out fully, so an interval of a few hundred ms is steadier.
- `4fsk`: the center of the four levels, from a k-means on the interval's histogram (25 Hz bins, +-8 kHz) started from
  its 1st and 99th percentiles, the later rounds using only the outputs near a level (a symbol's transition pulls
  it). The four are weighted alike, so a burst with more of one symbol isn't moved; `dev_hz` is half the outer
  pair's spacing (DMR: 1944 Hz).

A line: `t` (its first interval's start, s from the rise), `span_ms` (the intervals it covers), `hz` (the carrier from `freq`, the gateway's crystal taken out),
`dev_hz` and `symbols` (4fsk: the on-air time in symbols at 4800/s), `level_db`, `ms` (how much of its span was on
the air), `ppm`, `ppm_source`, `trusted` (the
correction is the sample clock's, trusted as measured), `tol_hz` (`ppm_tol` at `freq`), `die_c` (the die
temperature the board's crystal follows; `null` where not known), `transient` (`t` under 0.3 s: the key-up's
settling, left out of the summary's figures).

The channel is mixed with the correction as it was at the start; each 1 ms block is corrected again for the
correction its samples were written under (the engine reads the history behind the board's state, by up to its 2 s
on a busy W12). The engine notes the window at each tick; a block written between the tick before a change and
the one that saw it could be under either and is left out (about 10 ms a change). A chip move (a real step in the
samples, the window's `lo_ppm` with it) cancels out; a new estimate of the crystal (the clock fit, the table) moves
`hz` by the estimate's change, and `ppm` and the summary's `ppm_moved` say so.

The summary: `freq`, `mode`, `bw`, `interval_ms`, `t0`, `trigger_time`, `seconds`, `lines`, `level_db`,
`floor_db`, `snr_db`; `settled_hz` (the mean of the last 2 s), `start_hz` (0.3 to 1.3 s), `drift_hz` (the mean of
the second before `drift_s` (6) less `start_hz`; `null` for a shorter keying), `mean_hz`, `std_hz`, `min_hz`,
`max_hz` (the lines after the transient, weighted by `ms`), `ppm_moved` (the correction's range over the lines),
`trusted_throughout`, `settled_throughout` (`ppm_settled` on every line), `gap_ms` (samples the history overwrote before the engine got to them, or the front end's
filler), `warnings`, and the correction's fields with `freq_tol_hz` at the end (section 14.7). `std_hz` is the
radio's wander plus the measurement's noise. `warnings` lists what makes the figures less than the gateway's best,
empty when nothing does: `not_trusted` (a line's correction wasn't the trusted sample clock: the table, the AFC, a
fit timing afresh), `not_settled` (the board was still warming, its crystal moving), `ppm_moved` (the correction
changed mid-keying: a hold that lapsed), `gaps` (samples lost). The track runs either way.

`rfgbench.py track --freq MHz [--mode 4fsk]` writes the lines (and `{"summary": ...}`) as JSON to `--out` or
stdout, and the summary's figures to stderr, with a warning line for each of `warnings`.

### 14.8.1 What a transmit job measures

A `bench_tx` job's `{"tx_event": frame}` lines say what really happened, one frame format on every front end (the
`/tx` socket gets the same frames). `sent N bursts` in a job's log, `unkeyed`'s `seconds` and `done`'s `bursts` are the
job's own model: bursts handed to the modem, not bursts on the air (`unkeyed` says `"estimated": true`).

| Frame | Fields | Meaning |
|---|---|---|
| `modem` | `t`, `tx`, `space`, `model_left` | the modem's own TX bit changed (GET_STATUS, every 100 ms); its buffer space; the bursts the model says are still to go |
| `modem_flag` | `flag`: `quiet` (`outstanding`), `late` (`late_s`), `held` (`space`, `idle_space`) | the modem stopped transmitting with bursts due; still transmitting 0.5 s past the model's end; stopped with its buffer not empty |
| `tx_check` | `handed`, `timing`, `modem_tx_s`, `quiet`, `late`, `held`; with `timing` `heard`: `compared`, `heard`, `never`, `first_s`, `latest_s`; with `estimate`: `why` | a keying's account, once the modem has said it's done (1.5 s at most) |

`timing` is `heard` when a separate receiver decodes the job's frequency: an MMDVM modem with an SDR channel there
(a `tune` with a tap makes one). Each burst handed over is then matched against the bursts heard, up to 24 bit errors
apart. `first_s` and `latest_s` are seconds from the burst's modeled air time to the receiver's report, so `first_s`
is the path's own delay and a stall shows as a much larger `latest_s`; `never` counts bursts with no match.
`timing` is `estimate` otherwise, with `why`. On a W12 or a Pluto the SDR is the transmitter, and its receiver isn't a
separate witness: a W12 can't hear while it transmits and a Pluto's own leakage doesn't show what reached the air, so
those figures stay estimates, and `modem`'s `tx` is the SDR modem's own state.

### 14.8.2 A transmitter's PA ramps, from a capture

`tools/bench/burstramp.py FILE... [--bursts] [--json OUT]` measures each burst's power ramp in a `capture` or `capture-trigger`
file (with its `.json`). It needs numpy and runs where the file is. A `bursts` stream with `"ramp": true` (14.2) measures the same
figures on the gateway, burst by burst, with no I/Q streamed: edges agree with this tool to about 0.01 ms and levels to a few
hundredths of a dB on the same capture, `dev3_hz` (a least-squares fit there) to a few percent. A rise time alone misses a burst
that starts 8 dB over its settled level; these figures catch it.

Every figure is against the burst's own settled level (0 dB) and payload. t = 0 is the leading edge of the first symbol, and for
the falling edge the trailing edge of the last. Negative is before. Symbols come from the sync; voice B-F, with no sync, from the
30 ms grid of the nearest burst that has one. Rising and falling figures are given only where the burst opens or closes a
key-up, and only for levels at least 6 dB over the floor; otherwise `null`.

| Field | |
|---|---|
| `t_s`, `t`, `kind`, `sync`, `corr`, `anchored`, `first` | the payload's start (from the capture's start, UTC); `VOICE_A`, `VOICE_B_F` or the data type; the sync, or `GRID`; `first`: no burst in the 90 ms before |
| `settled_db`, `ripple_db` | the median level from 4 ms in to 4 ms before the end; the 0.1 ms envelope's spread there |
| `rise_ms["-40"…"-1"]`, `rise_30_3_ms` | the last upward crossing of each level before the 0.1 ms envelope holds there for 1 ms (a sag counts, a dip later doesn't), searched 14 ms before to 10 ms after t = 0 |
| `overshoot_db`, `overshoot_t_ms` | the 0.1 ms envelope's peak in the 4 ms from the -3 dB point, and when |
| `settle_1db_ms`, `settle_0p5db_ms` | when the envelope comes within the band and stays for 2 ms; `null` where `ripple_db` is over 0.4 or 0.2, as the band is then no bigger than the signal's own ripple |
| `sym1_db`, `err5_*_db`, `err12_*_db` | the level at the first symbol's center (half a symbol's mean, no lower than the floor); the mean and absolute mean error over the first 5 (1 ms) and 12 symbols |
| `fall_ms["-3","-10","-30"]`, `fall_3_30_ms` | the first downward crossings after t = 0 of the falling edge |
| `pre_db`, `empty_slot_db` | dB over the quiet floor in 0.5 ms bins: the 5 ms before t = 0, and 5 ms around the middle of the slot before (`null` if a burst is there) |
| `f_first1ms_hz`, `f_next2ms_hz`, `*_unreliable` | the mean residual frequency from the sync's, over the first 5 symbols with carrier (over -30 dB) and the next 10; unreliable when a symbol there is more than 20 dB down |

`--json` writes a line a burst and a last `{"summary": ...}`: the rate, `edge_res_us`, floor, SNR, the capture's own `clip_pct`,
`overflows` and `gap_samples`, and in `by_kind`, per kind, each figure's `median`, `min`, `max` and `n` (`first:KIND` for a
transmission's first burst, which has no burst before it).

`edge_res_us` is what the capture can claim on an edge: the larger of a sample and 0.7 / (one-sided bandwidth), about 112 us for
a 12.5 kHz channel at 48 kS/s. A rise under that is a limit, not a measurement. A wideband capture (over 150 kS/s) is cut to
120 kHz here, so it can claim about 12 us, if it doesn't clip: clipping makes the overshoot read low, and the text output warns.

### 14.9 What each front end does

`info` says what this bench can do: `stations[0].kind` is the transmitter, `signal_modes` the signal modes, `jobs`
each job's reason when it can't run. A client skips on those; a refused job's error gives the same reason, with the code `unsupported`.

| | W12 (LR2021) | PlutoSDR (AD9361) | MMDVM modem + RTL-SDR | MMDVM modem alone |
|---|---|---|---|---|
| `info`, `status`, sessions, `claim`, `hold` | yes | yes | yes | yes |
| `bursts`, `listen` (with the envelope option) | yes, on the LR2021 stream | yes | yes, on the SDR | no: no receiver |
| `capture`, `trigger`, `track`: cs8 wideband | yes, the LR2021's rate | yes | yes, cs8 is the RTL's own 8 bits | no |
| `capture`, `trigger`: channel taps, cs16 | yes | yes | yes | no |
| `capture`, `bursts`: `raw` | no (`unsupported`) | with the FPGA channelizer (`--fpga-chz`) | no (`unsupported`) | no |
| `rx_port` 2 on the receive ops (section 14.11) | no (`unsupported`) | rdofradio without `--fpga-chz` on a device that streams both ports; with `--fpga-chz`, after a tune with `"ports": [1, 2]` | no (`unsupported`) | no |
| `raw` with `rx_port` 2 | no (`unsupported`) | with the FPGA channelizer, the chip in its two-receiver mode and a design whose receive DMA has the second port's channels (`info`'s `rx_ports` is 2); else `unsupported` | no (`unsupported`) | no |
| `tx_port` 2 on the transmit jobs (section 14.11) | no (`unsupported`) | rdofradio on a device with two TX ports (with `--fpga-duc`, a DUC with its TX2 lane) | no (`unsupported`) | no |
| `rx`: FM, AM | yes | yes | yes, on the SDR | no |
| `tune`: center, taps | yes | yes | yes | no |
| `tune`: gain | yes | yes | yes | no |
| `run` `bench_tx`: `voice`, `csbk`, `data`, `raw` | yes | yes | yes, the modem in simplex | yes, on the modem's own band (a hotspot board: 70 cm) |
| `run` `bench_tx`: `outbound` | yes, the slot clock its own | yes, its own | duplex modem only: the modem's idle downlink and CACH; its slot times from a burst the SDR hears | no: the slot clock is counted in an SDR's samples |
| `run` `bench_repeater` | no (`unsupported`) | yes | duplex modem only: the modem's own receiver hears the input; `mode` `p25` and `nxdn` too | duplex modem only, as beside an SDR |
| `mssim` (confirmed-data responder) | yes | yes | yes: timing the serial port's and a key-up's, learned from what's heard back | no: it hears through an SDR's channel |
| `ipgw` (IP gateway) | yes | yes | yes | no: it hears through an SDR's channel |
| `tx`: FM, AM (signal modes) | yes | yes | no: the MMDVM serial protocol carries DMR bursts and its own airs' frames, and an RTL-SDR doesn't transmit | no |
| `tx` `fsk4` | yes | yes | YSF, P25 and NXDN whole frames only (`air`, section 14.6) | no |
| Noise on a transmit job, the `noise` mode (`features.noise`) | no: it sends frequency, not I/Q | yes | no: no I/Q to add it to | no |
| A voice job's lead before its first header (`features.lead`) | no | yes | no: the modem keys up on its own (its preamble, then `tx_delay`) | no |

What the last two columns can't do, and why:

- `tx` in FM or AM: `info.signal_modes.tx` has only `fsk4`, and the error says why. The modem takes DMR bursts and
  its own YSF, P25 and NXDN frames over its serial port: there's no way to give it audio or I/Q. The SDR beside it
  only receives. `fsk4` goes as one of those airs' whole frames (`air`), which the modem shapes itself.
- `outbound` and `bench_repeater` on a simplex hotspot (one transceiver): `jobs` names them. A repeater or an
  outbound needs the modem to send a CACH and hear another frequency while it transmits. A duplex board (two
  transceivers) runs them.

A running duplex modem and the SDR are independent. Both of the modem's frequencies are channels on the SDR
(`modem-rx`, `modem-tx`) when one window holds them, about 2 MHz apart on an RTL-SDR, so `bursts`, `capture` (cs8
wideband or a channel's cs16), `trigger` and `rx` work on either side while the modem runs. A wider split can't be
in one window: the SDR keeps the modem's RX, and a request for the TX side tunes the receiver for itself.

The third column needs only the modem and an RTL-SDR on a Linux host; [the reference](../reference.md) has the setup.
The last needs only the modem: its jobs transmit, and nothing on the host hears them (another receiver does). A hotspot board tunes its own band only: a job outside
it ends with the modem refusing `SET_FREQ`, whatever `tx_bands` allows.

### 14.10 The IP gateway: ipgw

`ipgw` runs an IP gateway ([fw/ipgw.md](fw/ipgw.md)) on the bench for a while, on one transmit frequency, in one of
two modes (`mode`):

- `routed` (fw/ipgw.md §9.2): `radio_net` is routed to the bench. A LAN host with the route `12.0.0.0/8 via <the
  bench>` (`tools/rfg_route.py`) sends to a radio's address with plain sockets and gets the answer from it. `hosts`
  (a list of `a.b.c.d/n`, default the bench's own subnet) are who may send in and where the radios' datagrams go.
  The bench needs the platform's route: a board, or rdofradio on Linux with CAP_NET_ADMIN; `unsupported` without,
  `busy` while the board's own ipgw app routes `radio_net`.
- `listen` (the default; fw/ipgw.md §9.1): one `payload: "ip"` route with a UDP port on the bench. A host sends whole
  IPv4 datagrams to that port, and the radios' come back from it: for a host that can't add a route (off the LAN,
  no root).

- **arm** needs a session. `freq` is a transmit frequency of the bench with a receiver channel that decodes DMR on
  it (or one a tune reaches, as `mssim`'s: held while armed). Mode `listen`: the bench opens a UDP socket on
  `listen` (0: any free port; the reply says which). Only datagrams from `to` (default: the address the request came
  from) are taken; the radios' go back to `to`'s port, or without one, to the port the last datagram came from.
  Mode `routed`: the reply has `radio_net` and `hosts` in place of `listen` and `to`. One gateway at a time: a second
  `arm` is `busy` until `disarm`.
- **Down:** each datagram, to a radio by its 12.x.y.z destination (`radio_net` 12.0.0.0/8), goes out as an
  unconfirmed rate 1/2 packet (SAP 4, MS data sync, TTL less one), after `preambles` data preamble CSBKs (0, the
  default, to 16: a radio saving its battery wakes on them, and a key-up's start loses them, not the header), from
  `id` (9999999 when 0), on
  `freq` at `cc` and the arm's power, one key-up each, on one carrier (`tx_open` as built, as a `raw` job's), at
  most 2 a second (`down_pps`). A radio heard on `freq` lately gets its packet with the color code it was heard with. A packet
  waits for the modem behind any running or queued job (2 s at most: then dropped, `tx.waited_out`), and jobs wait
  for its key-up. There is no listen-before-talk: the leases and the session are the bound.
- **Up:** data packets heard on `freq`'s channel (any destination) are put together, checked and sent on as whole
  datagrams, TTL less one: from the socket (`listen`), or as they are to a host in `hosts` (`routed`; to any other
  address: dropped, `no_route`). Confirmed ones are acknowledged through the same
  transmitter. The gateway's own packets heard back are dropped (`rx_dup`).
- **status** (any session, or none): `mode`; `lan` (routed: the bench's subnet now); `left_s` until it disarms
  itself; `up_packets`, `down_packets` (handed to the transmitter), `down_inbound` (listen), `routed_down`, `flows`, `heard` (the radios heard, by id); `tx`: `keyups` (sent), `failed`
  (refused or no bursts taken: `why`), `waited_out`, `queued`; `counters`: all of the gateway's (the `ip_gateway`
  object of `/api/status`).
- **disarm** (the arming session only) gives the final status with `armed` false. The gateway also goes at
  `seconds` and with its session.
- `rfgbench.py ipgw arm|disarm|status --freq MHZ [--cc N] [--id ID] [--preambles N] [--mode routed [--hosts NET..]]
  [--listen PORT] [--to IP[:PORT]]`.

### 14.11 Receive ports

A front end can have a second receive port (an AD936x's RX2 in its two-receiver mode). When the receiver hears on both,
`info` lists them, and every receive op takes `rx_port` (1 or 2; 1, the receiver's own, when not given): `claim`,
`release`, `tune`, `bursts`, `listen`, `capture`, `trigger`, `track`, `rx`, and a `run` that listens. Port 2 has its own
antenna input and its own gain, and shares port 1's LO and rate: it hears the same window.

- `info`: `port_mode` is how the front end feeds the ports (`"software"`: rdofradio's own channelizer; `"fpga"`: the
  FPGA's block, which takes port 1 alone until a tune switches it; `"single"`: one port). `ports_max` is the most ports
  it can hear on (2 with `"fpga"`: a tune with `"ports"` offers port 2). `ports` has one entry a port it hears on: `rx_port`,
  `gain` (dB; `null`: not known), `agc`, `tune` (as `info`'s, that port's), `taps_free` (channels a tune can still point
  there; `null`: not said) and `requests` (the requests on it now). `features.rx_port_stream` says the receive ops take
  `rx_port`. Each channel has `rx_port`; port 2's channels are its taps.
- Claims, tunes and streams are per port: a claim on 438.5 MHz on port 1 and one on port 2 don't wait on each other. A
  transmit job waits on a claim on either port. `release` with `rx_port` releases that port's claims and tune alone.
- `tune` with `rx_port` 2 sets port 2's taps and gain only. It has no `center` (`bad_request`: it shares port 1's), and a
  tap outside port 1's window is refused. A request at a port-2 frequency with no tap gets one, as on port 1.
- While port 2 is in use (a request on it, or a session's claim or tune), a port-1 tune that would move the center is
  refused `busy`. A port-1 tune that keeps the center (taps, gain) goes ahead, and port 2's streams
  run on. When the center does move (the untune of a port-1 tune that moved it), port 2's streams end.
- Each reply says the port: the claim reply has `rx_port`, a stream's `ready` line has `"rx_port": 2` on port 2, a
  `capture`'s `ready` has `rx_port`, and `status`'s claims list theirs.
- Refused on port 2: a `bench_repeater` and an `outbound` (`unsupported`: they hear on port 1), and a channel-tap
  stream on a receiver with no wideband I/Q (`unsupported`).

A front end whose channelizer takes port 1 alone (`port_mode` `"fpga"`, `ports_max` 2) switches to both ports on a
port-1 `tune` with `"ports": [1, 2]`. It leaves its own channelizer for both ports' plain samples and channelizes
port 1 in software, so the rate is capped (rdofradio: 1.536 MS/s) and the switch takes about a second with port 1
deaf. Port 1's channels, the receiver, AFC and transmit carry on as before; `info`'s `iq` goes from `"channels"` to
`"wideband"`, so the wideband ops work on port 1 too. `"ports": [1]` switches back, as does the end of the session's
tune (its `release` with `"tune": true` or the session's end); while port 2 is in use, the switch back waits until it
is idle. Refused:

| Case | Error |
|---|---|
| `ports` with `rx_port` 2, or not `[1]` / `[1, 2]` | `bad_request` |
| `[1, 2]` past `ports_max` | `unsupported` |
| a switch while another session or request uses the receiver, or port 2 is in use | `busy` |
| a raw `capture` / `bursts` while both ports stream | `unavailable` (a plain capture of either port has their samples) |

Locks: analysis on either port is shared. A port's gain and taps belong to whoever tuned that port. The center and the
rate belong to port 1, and moving them waits until port 2 is idle. Transmit is as before.

rdofradio hears on port 2 when its device streams both ports and it runs its own channelizer: port 2 gets a history
of its own, sample for sample with port 1's, and a receiver for its taps whose bursts go to the bench alone. Its
`--sim-sdr` does this with `--sim-iq2 FILE:MHZ` (port 2's recording) for the host tests (`rx2_bench_e2e`). The page
shows each port as an SDR card with its channels and its own spectrum. `rfgbench.py` takes `--rx-port N` on each
receive command, and `tune --ports 2` (or 1) for the switch. With `--fpga-chz`, the switch reads both ports through
the iio layer's two-receiver mode, and the sim does it with `--sim-iq2` (`rx2_dual_bench_e2e`). A block that takes
both ports' samples (its CAPS2 says so; the sim's `--sim-chz-ports`) needs no switch: a port-2 tap borrows one of its
channels with that channel's port bit set, both ports run at once at the block's rate, and `ports_max` is 2 from the
start (`rx2_fx_bench_e2e`).

**Transmit ports.** A transmitter with two ports (an AD936x's TX1 and TX2, both streamed) says so in `info`'s
`tx_ports` (2; 1 elsewhere) and `features.tx_port`. Every transmit job then takes `tx_port` (1 or 2; 1 when not
given): `run` `bench_tx` (`voice`, `csbk`, `data`, `raw`, `outbound`) and `tx` (each signal mode). The job's samples go
out of that port; the other port sends zeros with its attenuation all the way meanwhile, and the job's power goes with
its port. After the job, the transmitter is port 1's again (the transceiver's and the repeater's). A `bench_repeater`
and an `ipgw` key on port 1 alone. Both ports share one TX LO, so a port-2 job is placed in the window as a port-1 job
is.

| Case | Error |
|---|---|
| `tx_port` not 1 or 2 | `bad_request` |
| `tx_port` 2 where `tx_ports` is 1 | `unsupported` |
| `tx_port` 2 on a `bench_repeater` | `unsupported` |

rdofradio streams both TX ports when the device has them and, with `--fpga-duc`, when the DUC has its TX2 lane (its
CAPS2); the sim does it with `--sim-tx2 FILE` beside `--sim-tx` (`tx2_bench_e2e`). `rfgbench.py` takes `--tx-port N`
on each `tx` command and on `run` (before its `--`).

### 14.12 Measure: a plan measured on the board

`measure` runs a plan of raw captures on the receiver and measures each one on the board, so only the results cross the
network. The plan holds the receiver from its first raw capture to its last: the board retunes between steps, and
nothing transmits from the bench until it ends. A channel step (below) takes a channel's samples instead, the receiver
and the transmitter left running. rdofradio has it on a receiver with raw captures (a Pluto, and `--sim-sdr
--fpga-chz` for the host tests); `info`'s `features.measure` lists the analyses this build has, or is `false`.

Request: `{"op": "measure", "plan": PLAN}`. `rfgbench.py measure --plan FILE.json` sends one (the file is the plan,
or `{"plan": ...}`). PLAN:

| Field | Meaning |
|---|---|
| `steps` | the steps, in order (at most 256); each a capture and its analyses |
| `defaults` | any step field, for every step that doesn't give it |
| `repeat` | the steps this many times (default 1; 0: until the client closes the connection) |
| `keep_iq` | each capture's samples too, after its lines |
| `cal` | `[[hz, dB], ...]` (port 2's points `[hz, dB, 2]`): C(f) for this plan, in place of the board's table |

A step: `freq_hz` (the carrier), `center_hz` (default `freq_hz` + 10 % of the rate), `rate` (520834-61440000 S/s,
default 960000), `gain_db` (default the receiver's own; needed on port 2), `rx_port` (1 or 2), `seconds` (up to 10, and
16777216 samples), `settle_s` (left out at the start, default 0.03), `source` (`"raw"`, the default, or `"channel"`:
below), `analyses` (a list of names, or objects
`{"type": name, field: value}`; an analysis's fields may also be in the step or the defaults):

| Analysis | Fields | Record |
|---|---|---|
| `power` | `bw_hz` (12500), `threshold_dbfs` (default halfway between the floor and the top), `edge_s` (0.005, trimmed off each keyed part), `min_s`, `gap_s` | `power`: `mean_dbfs`, `dbm`, `segments` (each keyed part: `t0`, `t1` from the capture's start, `utc0`, `utc1`, `mean_dbfs`, `dbm`), `segments_total` |
| `fm` | `bw_hz` (16000) | `fm`: `cfo_hz` (mean), `cfo_min_hz`, `cfo_max_hz`, `dev_pos_hz`, `dev_neg_hz`, `dev_rms_hz`, `power_dbfs`, `dbm`, `seconds` (keyed time used) |
| `acp` | `offsets` (Hz, or `{"hz", "bw_hz"}`; default ±12.5 and ±25 kHz) | `acp`: `main_dbfs`, `main_dbm`, `channels` (`offset_hz`, `bw_hz`, `dbc`, `floor_dbc`) |
| `spurs` | `threshold_dbc` (-70), `exclude_hz` (12500 about the carrier), `max` (20) | `spurs`: `carrier_dbfs`, `floor_dbc_hz`, `peaks` (`hz`, `offset_hz`, `dbc`; `lo`: at the LO, `image`: a stronger peak's image) |
| `ramp` | `tol_hz` (100) | `ramp`: each keyed part's `rise_ms`, `fall_ms` (10-90 %), `overshoot_db`, `flat_dbfs`, `settle_1db_ms`, `pre_dbfs`, `post_dbfs`, `cfo_hz`, `cfo_5ms_hz` (the offset each 5 ms from the rise), `freq_settle_ms` (until within `tol_hz`); and the worst of each |
| `harmonics` | `n` ([0.5, 2, 3, 4, 5]), `bw_hz` (25000 × n), `gain_db`, `seconds` (0.2), `two_gain_db`, `tol_db` (1) | `harmonics`: `fundamental_dbfs`, `n` (each: `n`, `freq_hz`, `gain_db`, `dbfs`, `dbc`, `floor_dbc`, `below_floor`, `cal`, and with `two_gain_db` `gain2_db`, `dbfs2`, `delta_db`, `tracks`) |
| `cal` | `ref_dbm` (the level at the radio's port; needed), `store` | `cal`: `ref_dbm`, `dbfs`, `c_db`, `stored` |
| `sweep` | `start_hz` (70e6), `stop_hz` (3000e6; up to 6000e6), `rate` (30.72e6), `samples` (65536 a hop), `peaks` (3 a hop), `inband_hz` (5e6 about `freq_hz`), `threshold_dbc` (-60), `threshold_db` (-100, with no fundamental), `dc_guard_hz` (100e3) | a hop line each hop, and the record's `sweep` (below) |

Every analysis but the sweep shares the step's capture. The spectral ones (`acp`, `spurs`) use a Welch spectrum
(Blackman-Harris, `rbw_hz` 250, `averages` 64) over the keyed parts; the record's `spectrum` has `rbw_hz`, `averages`,
`main_dbfs` and `floor_dbfs_hz`. `harmonics` makes one more capture a harmonic (two with `two_gain_db`: the second
`two_gain_db` lower): a harmonic the front end makes itself doesn't drop with the gain, one at the radio's port does, so
`tracks` says whether `delta_db` is within `tol_db` of the gain's step. `ramp` is the envelope's: 10-90 % of each keyed
part's flat top; `bursts` `ramp` (14.2) is a DMR burst's, against its symbols.

A channel step (`"source": "channel"`) measures the FPGA channelizer's output for the channel at `freq_hz` on
`rx_port`: a receiver channel on port 1, or a tap a `tune` points there (port 1 or 2; the nearest within 3.25 kHz). It takes the
channel's next samples, 48 kS/s, as they come: nothing retunes, the receiver keeps its channels and a transmitter can
stay keyed meanwhile (the conducted rig: TX2 keyed, RX2 measuring; rdofradio with `--fpga-chz`). So it takes no
`rate`, `center_hz` or `gain_db` (the port's own gain stands), and only `power`, `fm`, `cal` and `ramp` (the others
need a raw capture's span). Its levels are dBFS of the ADC's full scale, as a raw capture's, but `clip_pct` counts only
the channel's own samples: a clipping ADC outside the channel doesn't show. `power`'s threshold sits halfway between the
floor and the top; a carrier on for the whole capture has neither, so give `threshold_dbfs`. A duplex calibration moves
the RX LO for about a second: a channel step waits it out, and starts again (a new `capture` line) when one comes
during it. After a raw step (in the same plan or one just before) it waits until the stream has settled, up to
1.5 s after the capture, since the frames made up for the capture's silence would land in its samples. Refused: `no channel hears` the frequency, a tap moved during the capture, samples lost. The record's
`source` says which (`"raw"` or `"channel"`); the host test is `measure_ch_e2e` (`host-tests/test_measure_ch.py`).

A loopback (a TX port cabled through a pad to an RX port: the Pluto's TX2 to RX2) is measured with channel steps:
`rfgbench.py loopcal --freqs MHz... --power-dbm P --gain G [--tx-port 2] [--rx-port 2] [--seconds 1]`. In one session,
at each frequency, it tunes the receiver there (`center` 0.2 MHz above it, `"ports": [1, 2]`, a port-2 tap at the
frequency and `gain` G), takes the channel's floor, keys an unmodulated FM carrier on the TX port at P, and measures
once the channel is 10 dB over the floor (a job keys a second or two after its `started`: a step taken sooner reads
the floor). Each frequency's JSON line has `rx_dbfs` (the channel's mean), `loop_db` (`rx_dbfs` − G − P: the loop's
gain, the pad in it), `floor_dbfs`, `snr_db`, `spread_db`, `cfo_hz`, `clip_pct` and the job's `tx_fault`. It's relative:
nothing is stored. On the Pluto through 40 dB at 0 dBm and 30 dB gain: −21.8 dBFS at 440 MHz, −24.3 at 136.5, 60 dB
over the floor, repeats within 0.7 dB (2026-12-06).

A sweep is a step of its own. It hops `0.8 × rate` at a time across `start_hz`-`stop_hz` and measures each hop's
spectrum, left out: the DC guard about each hop's LO, and the outer 10 % each side. With `freq_hz`, the hops move so
the carrier sits 0.2 of the rate above a hop's LO, clear of its DC guard. A hop line: `{"hop": {"step", "pass", "i",
"center_hz", "gain_db", "t0", "clip_pct", "dbfs", "dbm", "floor_dbfs", "peaks": [[hz, dbfs], ...]}}`. The record's
`sweep`:

- `start_hz`, `stop_hz` as measured; `asked_start_hz`, `asked_stop_hz` when the board's LO range cut them. `lo_min_hz`
  and `lo_max_hz` are that range: nothing below `lo_min_hz` less 40 % of the rate is seen, nor anything within
  `dc_guard_hz` of a hop's LO (a Pluto's AD9363 tunes from 70 MHz; `null`: not known).
- `hops`, `fs`, `t0`, `t1` (the first hop's start, the last's end), `fundamental_hz`, `inband_hz`.
- Sums over every hop, in `unit` (`"dbm"` with C(f) for every hop, else `"in_db"`: dBFS less the gain): `in_band`
  (within `inband_hz` of the carrier), `out_band` (all the rest, the noise in it too), `out_excess` (the rest's bins
  6 dB or more over their hop's floor, less the floor: what the transmitter adds), `fundamental` (the carrier's peak).
- The same in dBc, against `fundamental`: `in_band_dbc`, `out_band_dbc`, `out_excess_dbc`.
- `peaks`: the strongest outside `inband_hz`, over `threshold_dbc` (or `threshold_db` with no carrier), at most 64:
  `hz`, `dbfs`, `gain_db`, the level in `unit`, `dbc`, `image` (a stronger peak's image about its hop's LO).

At 30.72 MS/s and 65536 samples a hop, 70-3000 MHz is 120 hops of 2.1 ms of samples each; the time a hop takes on
a Pluto (the retune and the DMA buffer's setup) isn't measured yet.

Replies, JSON lines:

- `{"ready": t, "measure": true}` once the plan has the receiver.
- `{"capture": {"step", "pass", "sub", "center_hz", "fs", "rx_port", "gain_db", "t0", "settle_s", "seconds"}}` as each
  capture's samples start: `t0` is its first sample's UTC (the settling ones included), so a client keys a transmitter
  on it. `sub` 0 is the step's own capture, then the harmonics' or the sweep's hops. `gain_db` is what the chip took.
- `{"record": {...}}` once a step's last capture is in. Its head: `step`, `pass`, `freq_hz`, `center_hz`, `fs`,
  `rx_port`, `gain_db`, `t0` (after the settling), `sc0` (the sample counter: the plan's samples so far), `samples`,
  `settle_s`, `clip_pct`, `peak_dbfs`, `cal_db` (C at `freq_hz`, `null` with none), `channel_dbfs` (the whole capture
  in `bw_hz`), `floor_dbfs`, `top_dbfs`, `threshold_dbfs`, `keyed`; then each analysis's object. A capture that failed:
  `{"record": {"step", "pass", "sub", "error"}}`, and the plan goes on with the next step.
- With `keep_iq`, after each capture's lines: `{"iq": {"seq", "n", "sc", "flags"}, "bytes": N}` frames of its samples
  (int16 I, Q, the ADC's counts: ±2048 on an AD936x), the settling ones included. The next capture waits until the
  client has them.
- `{"done": {"captures", "failed", "seconds", "stopped"}}`.

dBm = dBFS − gain + C(f). C(f) is per receive port, the step's `rx_port`'s. It comes from the plan's `cal`, else the
board's table: rdofradio's `--meas-cal FILE` (`[[hz, dB], ...]`, a point `[hz, dB, 2]` being port 2's; read at start,
interpolated in frequency; past its ends it holds the end's value within 1 %, and gives none beyond), which a `cal`
analysis with `"store": true` adds to (from a reference of `ref_dbm` at the port, into its step's port's table) and
rdofradio writes back when the plan ends. With no C at
a frequency, its `dbm` fields are `null`; every dBc figure stands without it.

Refused: a plan this can't read, or a field out of range (`bad_request`, naming it); a plan while another runs
(`busy`); an analysis this build leaves out (`unsupported`, below); a receiver with no raw captures (`unsupported`).
Closing the connection stops the plan after the capture in progress; the receiver goes back as it was.

The build: `RDOF_MEAS` (CMake; `full` by default) picks the analyses. `full` has them all (Rust feature `meas_full`).
`basic` has `power`, `fm` and `cal` (`meas`), and `off` has no `measure` (`features.measure` is `false`). `full`
also has the specialized ops, which a test bench needs and a user's gateway doesn't: the `p25` signal mode (section
14.6), `fsk4`'s `air` on a modem and the `site` op (section 14.13). The
analyses are in `rust/src/meas.rs` (C API `sdr/include/rdof/sdr/meas.h`); the Pluto's image takes `RDOF_PLUTO_MEAS`
(`tools/pluto/build.sh`, `off` by default): `basic` adds 12 KB of xz and `full` 19 KB. With the simulators out
(2026-11-30), a `basic` image fits the 605 KiB the Pluto's flash holds, with 2 KB to spare; a `full` one is 5 KB past
it (a full image there left 68 KB free, and the next write failed), so it runs from RAM. The host test is
`measure_e2e` (`host-tests/test_measure.py`).

### 14.13 Site: a test site in place of the settings

A test needs a site to talk to: a DMR Tier III site with one carrier (a composite TSCC) or several, with simulated
MSs on the air beside the radio under test. The `site` op runs one in place of the gateway's settings, so a test never
edits them. rdofradio only, built with `RDOF_TIER3` and `RDOF_MEAS` `full` and started with `--config` (a board, or
rdofradio without them, answers `unsupported`).

```json
{"op":"site","action":"start","carriers":[{"out":438.75,"in":438.25,"chan":1,"tscc":true},
  {"out":438.625,"in":438.375,"chan":2}],"cc":2,"seconds":1800,"air_ms":2,"air_tg":1,
 "tier3":{"system":{"model":"small","net":5,"site":1,"par":"ab"},"services":{"transmit_interrupt":true}}}
```

- `start` takes the site; the gateway checks it, answers, and starts again with it about 0.5 s later. The client
  reconnects (`restart_s` says about how long it takes) and asks `status` until `running` is true. Meanwhile nothing
  answers. A start while a site runs replaces it the same way.
- The site's settings are the `--config` file's with its frequencies, apps, networks and defaults left out, its first
  SDR device sending every carrier, and a `tier3` app (docs/spec/fw/tier3.md 4) named `BENCH-SITE`. The file itself
  is never written: the request is kept in RAM (`$TMPDIR`, else `/tmp`: `rdof-bench-site-PORT.json`) and the
  program starts again with the same command line and `--bench-site FILE`.
- Fields: `kind` (`t3`, the default; a P25 site is the `tx` op's `p25` mode with `carriers`, section 14.6);
  `carriers`, 1 to 4: `out`, `in` (MHz), `chan` (1 to 4095; the carrier's place by default), `tscc` (the first carrier
  when none says); `cc` (the settings' `defaults.cc`, else 1); `seconds` (1800; 10 to 14400); `air_ms` (0 to 64: the
  simulated MSs on carrier 1, rdofradio's `--air-ms`), `air_id` (1000001: the first one's ID, the rest follow) and
  `air_tg` (1: their talkgroup; each registers with it a few seconds in), `air_ambe_hex` (their voice: AMBE+2
  frames of 9 octets in hex, up to 4096, looped through each call; near-silence without it); `tier3`: the app's other settings as
  tier3.md section 4 has them (`system`, `registration`, `services`, `timers`, `tg`, ...; `system` is small, net 5,
  site 1, PAR AB and `registration` open unless given; `carriers`, `type` and `name` are the op's); `network`: true
  keeps the settings' networks (the site on the MQTT network; off by default, the site alone).
- Each carrier's `out` must be a transmit frequency of this bench (`refused`). The rest is checked as a start would
  check the settings, before anything stops: a bad field or a site the settings can't run is `bad_request`.
- `air`: `line` is one line for the air MSs, as the MQTT network's `air-ms` topic takes it (tier3.md 9.4): `1000001
  group 1 3000`, `1000002 ginterrupt 1`, `1000001 ambe FILE`, ... A bad line, or an ID not among them, is
  `bad_request`; no site, `unavailable`.
- `status`: `left_s`, the carriers' outs, and `air`: each air MS's `id`, `state` (`idle`, `access`, `waiting`,
  `payload`), `registered`, `ch`, `calls_done`, `calls_failed`, `last_reason`, `heard_src`, `heard_dst` (the last
  call it followed), `on`. With no site, `last` says how the last one ended: `stopped`, `not started: REASON` (its
  settings refused at the restart), or `ended on its own (exit N): REASON` (a crash or a site that didn't start; a
  supervisor, the Pluto's `run.sh`, starts the settings again).
- `stop`, or the site's `seconds` running out: the gateway starts again with its settings.
- Other jobs run beside a site as beside a trunked site from the settings: a job that takes the modem pauses
  carrier 1, and one that moves the TX LO leaves the other carriers unsent meanwhile.

From the shell: `rfgbench.py site start --carrier 438.75:438.25 --carrier 438.625:438.375:2 --air-ms 2 --air-ambe
FILE --wait 60`, `site status`, `site air 1000001 group 1 3000`, `site stop --wait 30`.

The host test is `bench_site_e2e` (`host-tests/test_bench_site.py`); the request's settings are made by
`rust/src/benchsite.rs` (C API `common/include/rdof/benchsite.h`).

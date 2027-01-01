# A Tier III site on a duplex MMDVM modem

A trunked site ([tier3.md](tier3.md)) whose one carrier goes out of a stock duplex MMDVM modem (an MMDVM_HS dual
HAT) instead of an SDR. It runs on the modem alone (3.7), or with an SDR receiver (an RTL-SDR) beside it hearing the
carrier's out and in (3.1-3.6). With the receiver it has run on air as the second site of a two-site system
([tier3.md](tier3.md) 13.2), with limits: a radio decodes fewer of its TSCC blocks than the SDR site's and sends
each registration twice. On the modem alone it has run on air too, with calls and texts to a radio. The logic is Rust
(`rust/src/t3hat.rs`, `t3fetch.rs`, C API `rdof/t3hat.h`), the device glue C
(`sdr/cli/rdofradio_t3.c`, `rdofradio --tier3`).

The stock firmware keeps its own slot clock and its own CACH, and plays the host's bursts from one queue per
timeslot. The host can't say which slot a burst goes in; it can only choose when to write it. Section 2 is what
the stock modem does, as measured and as expected; section 3 the design that places bursts on slots anyway; section 5
what a firmware change would make exact.

## 1. Setup

- `rdofradio DEVICE --allow-tx --mmdvm PORT --config HOST.json --tier3 SITE.json [--hat-lead IDLE_MS,BUSY_MS]`:
  `--config` is the gateway's own settings (the modem's offsets and levels, the receiver's channels, HBlink, MQTT, the
  bench), `--tier3` a settings file with the `tier3` app and its one carrier. `DEVICE` is
  optional (3.7). The site takes the modem; the gateway's
  own unit on it (a transceiver or repeater) doesn't start. The receiver gets channels on the carrier's out and in
  when `--config` doesn't have them. The leads are 132 and 161 ms by default (3.3, H10).
- The site file: the carrier's out transmitted by a `modem` device (`mmdvm_hs` or `mmdvm`, not a radio hotspot),
  its in heard by an `sdr` device when one is listed, else by the modem (3.7). One
  carrier only (the TSCC; TS2 a payload channel, TS1 too while a composite TSCC
  carries a call, tier3.md 3.19). Its MQTT network is its own (the site's node), beside the gateway's.
- `--mmdvm sim-hat` (no SDR): the stock modem simulated (section 4), for the host tests.
- The modem is set up duplex with only DMR enabled (`SET_CONFIG`, `SET_FREQ`, `SET_MODE` DMR) and no `DMR_START`:
  the site keys it with its first write. A bench job that needs the modem pauses the site (nothing written, no status
  polls, `DMR_START 0`); after it the modem is set up again and the site places its slots anew.

## 2. The stock modem

### 2.1 Measured

MMDVM_HS_Dual_Hat firmware v1.5.2, on a UHF channel near 460 MHz, RF level 40, an RTL-SDR at 1.536 MS/s (gain 0,
0.64 ppm set) decoding its out. Bursts were queued by a bench outbound job (a TS2 call from 3 s, 20 superframes, and
a TS1 call from 8 s, 10 superframes), the CACH of each burst read from the receiver. The job keyed with `DMR_START 1`
and didn't poll `GET_STATUS`. Each finding's second paragraph reads it against the expected behavior (2.2).

- **H1 (2026-11-13), keying.** `DMR_START 1` alone keys about 0.2 s (7 of its own idle bursts) and drops. With
  bursts queued it keys and stays keyed; it drops about 180 ms (6 slots) after both queues run empty. Each key-up
  starts its slot grid at a new phase (a -1.94 ms shift seen between two). The first CACH after a key-up is a
  single-fragment short LC (LCSS 0, AT 1, TC 2 twice).

  Read again: the drops are the modem's watchdog (E1), as the job never polled `GET_STATUS`; with polls the modem
  holds its key on its idle fill with nothing queued. The new phase is when the keying command was taken (E2). The
  modem makes no LCSS 0 CACH, so that first CACH is most likely the transmitter's turn-on damaging it.
- **H2 (2026-11-13), idle fill.** A timeslot whose queue is empty gets the modem's own idle burst (data type 9),
  with its CACH. The carrier stays up on that as long as the other timeslot has bursts.
- **H3 (2026-11-13), queues.** One FIFO per timeslot, independent. Bursts queued before the key-up built a backlog
  that aired 0.54-0.63 s (TS2) and 0.09-0.15 s (TS1) after the slots they were meant for: the host can't place a
  burst on a slot by its content, only by when it's written.

  Read again: TS2's 0.54-0.63 s is about the 20-slot hold after `DMR_START 1` (E2: the queues not read for 600 ms),
  TS1's 0.09-0.15 s about the fetch lead (E3). A key-up by a write has no hold.
- **H4 (2026-11-13), the AT.** The AT bit of the CACH whose TC names timeslot x is 1 while the other timeslot's queue
  holds a burst of the host's: set about 4 slots before the first queued burst aired, cleared in the CACH right
  after the last one played. That is this repo's pairing (tier3.md 3.2: the CACH before TS2 carries TS1's inbound
  AT). So a TSCC fed ahead on TS1 shows AT 1 in every random access CACH, and MSs wouldn't send. Written just in
  time (the queue empty when the CACH is built), the AT is 0; a slot earlier, 1.

  Read again: "4 slots before" is the fetch lead (about 106 ms, E3) plus the CACH's 24 bits; E4 gives the windows.
- **H5 (2026-11-13), the short LC.** A 4-CACH cycle (LCSS 1, 3, 3, 2), its first fragment in the CACH before TS1.
  The modem repeats the last `DMR_SHORTLC` it was given (the job's Activity Update stayed on through both calls; the
  modem makes no Activity Update of its own) and goes to the Null short LC about 60 ms after the last burst, idle
  before it unkeys.

  Read again: the cycle count is the modem's own and never reset (E5), so which timeslot its first fragment comes
  before can differ from one key-up to the next. The Null short LC is a cycle latched with both queues empty.
- **H6 (2026-11-13), its clock.** Slot period 46079.86 receiver samples over 9.24 s: -3.0 ppm against the
  receiver; with the receiver's +0.64 ppm setting the modem's clock is about 3.6 ppm fast. Each burst within 0.19 ms
  (8.9 samples rms) of the fitted line.
- **H7 (2026-11-13), RF.** The carrier came out +622 Hz high with the board's tx offset -175 Hz. The receiver
  clipped 3.8% of its samples at gain 0 a few meters away.

  Read again: the slot clock and the RF synthesizer both come from the board's 14.7456 MHz TCXO (E9), so they should
  show the same error. +622 Hz less the -175 Hz offset is +797 Hz, about +1.7 ppm at the carrier's frequency, against H6's
  3.6 ppm: check the receiver's frequency reference and how the offset is applied before trusting either number.

H8-H13 are from the site itself (`--tier3`, this repo's writer polling `GET_STATUS`), same board and receiver, the
TSCC on the same channel: lead sweeps with `--hat-sweep` (both leads stepped, no catch-up, both queues flushed at each
step, a 2.5 s window per step) with `--hat-mark`, three runs (185 down to 95 ms by 2, twice; 95 up to 185 by 3). The
leads are host write times against the air time the receiver gives (3.1), so they include the serial line and the
receiver's own latency.

- **H8 (2026-11-13), the fetch and far edges.** Both timeslots on their slot for leads 115-173 ms in all three runs;
  at 113 ms and under, a slot pair late; at 175 ms and over, a slot pair early. The window is 60 ms wide (one slot
  pair), its edges the same within 2 ms in both directions and on both timeslots.

  Read again: E3's fetch is about 110 ms of true lead, a few ms past 106-107 + 3.2; the far edge is the fetch of the
  pair before. The simulated modem's fetch is now 110 ms.
- **H9 (2026-11-13), the AT edge.** The AT heard is 0 for leads up to 145 ms and 1 from 149 ms (147 ms mixed, 6 of
  42), on both timeslots, all three runs. Windows in host lead: AT idle 115-145 ms, AT busy 149-173 ms.
- **H10 (2026-11-13), the short LC.** Written with the cycle's first burst, every cycle aired as written for leads
  119-173 ms; at 115-117 ms and at 175 ms (the window's edges) the cycles were the Null short LC; under 113 ms each
  aired a cycle (120 ms) late. With H9, everything holds for leads 119-145 ms (idle) and 149-173 ms (busy): the
  defaults are now their middles, 132 and 161 ms. With those, over several minutes and four starts: every burst on
  its slot on both timeslots, the AT as the controller's on all, each short LC cycle as written, queues 0-1 deep.
- **H11 (2026-11-13), queue depth.** `GET_STATUS`'s free space reads 28 empty, 27 with one burst queued, 24-25 with a
  backlog of 3-4 (free bytes / 35, E6). In the window the depth is 0 or 1 at each poll, never more.
- **H12 (2026-11-13), the key-up.** On each start the receiver first hears bursts 52-74 ms after the keying write,
  then the grid starts again (a new phase) 88-90 ms later: the modem's first slots after a key-up don't hold their
  phase. The second grid's first slot airs 134-164 ms after the keying write. Bursts written before placing are
  still queued then (TS1 bursts 6 slots late at placing, on all four starts); the placing's `DMR_ABORT` of both queues
  clears them, the timeslot on its slot 8 slots later.
- **H13 (2026-11-13), late and early hold.** A timeslot that aired early (written past the far edge, or after each
  of three starts: about 44 slots a pair early per timeslot, 2.6 s) kept airing early after the lead went back into
  the window, with its queue 0-1 deep, until one slot got the modem's own fill;
  then it was on its slot. Late after a lead under the fetch likewise held for a few seconds with the queue 0-1 deep
  and `DMR_ABORT`s sent. So the modem's fetch-to-air time isn't fixed: it moves by a slot pair and stays there until
  a fill. Leaving one slot of that timeslot unwritten puts it back (one line, "left unwritten ... it aired early";
  back on its slot within a second, once; after four starts with it, no early bursts at all). The simulated modem
  doesn't model this.

  Read again: the "early" TS2 reported on the first deploy wasn't this: the host's idle burst and the modem's own
  fill are the same, and the oldest pending one was matched to the fill before the first TS2 write, putting every
  TS2 match after it one pair early. A match now needs the burst written at least 80 ms before its air time (3.4).
- **H14 (2026-12-12), the hold.** A bench outbound (`DMR_START 1`, then `DMR_DATA1/2` timed from the receiver's
  slot clock) at 425.05 MHz, heard by the Cubie's RTL-SDR. Bursts written during `DMR_START`'s hold aired when it
  ended, 520-730 ms after the first burst heard (varying run to run), as a block: the first two a few slots early,
  the rest one pair early (the queue stayed a burst deeper). Written only once the clock is past key-up + 0.75 s
  and 80 ms ahead of the slot (`OB_LEAD48`), every burst aired in its slot: 7 of 7 runs, 36-54 call bursts each, on
  TS1 and TS2, each record's time within 1 ms of the burst heard.
- **H15 (2026-12-22), set up while keyed.** `SET_FREQ`, `SET_CONFIG` and `SET_MODE` sent while the modem is still keyed
  from another run leave it with nothing on the air, while its status replies show it keyed and taking every burst on
  time. 18 starts of a build without the wait in 3.7, in mixed order: set up 0.12 to 0.70 s after the old run's end,
  with the old carrier still up, 6 of 6 were silent; set up 1.18 s or more after it, with the carrier gone, 12 of 12
  were on the air. The old carrier dropped about 1.1 s after the run's end, as the watchdog would have it (E1). Before
  that, 6 of 6 restarts with no pause were silent on two builds, and 5 of 5 with 1 s or more were on the air. With the
  wait in 3.7, 13 of 13 were on the air 0.25 to 0.83 s after the old run's end: each found the modem still keyed, and
  its transmitter was off 116 to 118 ms after it was set idle.
- **H16, a full-size board's status.** A full-size MMDVM board (STM32, firmware from 2018) running the site with no
  receiver: its empty queue reads 9 free (not 28), and its status keeps counting a burst after the fetch. A lead sweep
  (`--hat-sweep 100,250,10,4`, both leads stepped) read TS1 on its slot for leads 150-200 ms and TS2 for 210-250 ms and
  over, where a hotspot board reads 115-173 ms on both. So the status frees TS1's place about 40 ms and TS2's about
  100 ms after the fetch. At the usual leads (132 / 161 ms) half of TS1's bursts read a slot pair late and TS2's queue
  always read too deep: about 100 flushes and 100 slots left unwritten every 10 s, the control channel's answers among
  them.

  The slot clock was the only difference in the reports: 92 to 204 ppm fast in every silent run long enough to
  tell, -5 to 22 on the air. A report reads +0.00 for the first 60 s, as no figure is known yet. No silent run with a
  right clock has been seen. Which of the three commands does it isn't known.

  A bench job that took the modem 0.3 to 0.6 s after a repeater got it back failed the same way, every time; the job
  now sets it idle and waits for its transmitter to go off first, as a start does.
- **H17, a full-size board's AT.** The modem builds each CACH itself, and its AT reads busy while the other timeslot's
  queue holds a burst (E4). A full-size board needs its bursts queued 210-260 ms ahead to air on their slot, so TS1's
  queue never empties, and the inbound AT reads busy in nearly every frame of the control channel, whatever the site
  wants: 97 of 99 CACH busy on air at the usual leads, and busy at every lead from 110 to 280 ms. A radio that waits
  for an idle inbound before it sends a request (as 361-4 has it) then never sends one. A TS1 slot left unwritten
  empties that queue, so the modem's own idle burst goes out there and the CACH before the next TS2 reads idle: with
  every second TS1 Aloha left unwritten, 164 of 164 such CACH read idle on air, and a radio that waits for an idle
  inbound registered and called at once.

### 2.2 Expected

How the stock modem is expected to behave in duplex DMR, at 9600 b/s (a slot 288 bits, 264 burst and 24 CACH,
30 ms). The design (section 3) and the simulated modem (section 4) follow this; section 2.3 lists what's still to
measure.

- **E1, the watchdog.** Once keyed in duplex DMR the modem runs on, filling empty slots with idle bursts; it stops
  only on `DMR_START 0` or on leaving DMR mode. With no `GET_STATUS` for about 1.0 s it drops to IDLE (a `DMR_DATA`
  write doesn't reset that timer): it stops taking bursts, plays out its TX bit buffer (about 1024 bits, 107 ms) and
  unkeys. A `DMR_DATA` write while IDLE puts it back in DMR.
- **E2, key-up.** Unkeyed, `DMR_START 1` or a `DMR_DATA1/2` write sets it to send TS1 next: the first thing on air
  is a TS1 burst with no CACH before it, its phase set by when the command was taken. `DMR_START 1` also starts a
  20-slot (600 ms) hold: the queues aren't read (idle fill) and the AT is 0. A key-up by a write has no hold.
- **E3, the fetch.** A burst is taken from its timeslot's queue about 105.8-106.6 ms before its first bit reaches the
  modulator (the TX bit buffer kept at 1016-1023 bits), plus the modulator's and transmitter's latency. A burst that
  misses its fetch airs 60 ms later on the same timeslot. On air: TS1 burst, CACH (TC TS2), TS2 burst, CACH (TC
  TS1), and so on; each CACH is built 264 bits after the burst before it was taken, the burst after it 24 bits later.
  A `DMR_DATA` frame (37 bytes) takes about 3.2 ms on the serial line at 115200 baud.
- **E4, the AT.** The AT of each CACH is 1 when the other timeslot's queue holds a burst as the CACH is built (about
  106 ms before it airs), except during E2's hold. For a TSx burst to air at T, by when its queue has it: between
  T - 166 and T - 138.5 ms, the CACH after the TSx burst before it says AT 1; between T - 138.5 and T - 106 ms, AT 0,
  and the burst still makes its fetch. Under T - 106 ms it airs at T + 60 ms.
- **E5, the short LC.** `DMR_SHORTLC` takes 9 bytes (the 68 bits of the Hamming-coded short LC first; the modem
  interleaves). The modem keeps its own 4-CACH count (LCSS 1, 3, 3, 2), never reset, not by `DMR_START` nor a
  key-up. It latches the short LC as it builds the LCSS 1 CACH (about 106 ms before it airs): the last `DMR_SHORTLC`
  it took, or, with both queues empty then, the Null short LC for the whole cycle. A `DMR_SHORTLC` later than that
  lands a cycle (120 ms) late. The burst after that CACH is taken 24 bits after the latch, so a burst written at least
  2.5 ms before its fetch keeps its queue non-empty at the latch.
- **E6, queues and status.** Each timeslot's queue is 1000 bytes, a burst 33 (30 fit; the 31st write is NAKed with
  code 5). A `DMR_DATA` payload is 34 bytes, the first ignored. The v1.5.2 `GET_STATUS` reply is 13 bytes; from the
  frame's 0xE0: byte 4 the state (2 DMR, 0 IDLE: the watchdog fired), byte 5 the flags (bit 0 the transmitter keyed,
  bit 2 RX overflow, bit 3 TX bit buffer overflow), bytes 7 and 8 TS1's and TS2's free space in bursts (free bytes /
  35: 28 empty).
- **E7, `DMR_ABORT`** (payload 1 or 2) sets a flag for the timeslot: its next write empties its queue first. An idle
  fill on that timeslot before then clears the flag without a flush.
- **E8, the inbound.** In duplex the modem's `DMR_DATA1/2` to the host carries only a timeslot tag, no slot number or
  time. While keyed, each received bit is tagged with the outbound timeslot being sent at that moment; the tag moves
  about 9 bytes into each outbound burst, shifted by `SET_CONFIG`'s DMR delay byte. The payload is the control byte
  (the data sync bit and data type, the voice sync flag, or the voice burst's number 1-5), the 33 burst bytes and, in
  some builds, 2 RSSI bytes. A report goes out when the receiver reaches the burst's end, 108 bits (11.25 ms) after
  the end of the sync it found (voice B-F by the timing of the last sync), then a small near-constant receive latency
  and 3.2 ms of serial line. A data sync that fails the color code check sends nothing; after 13 slots with no sync,
  `DMR_LOST1/2`. Nothing comes while no MS sends; unkeyed, another receiver runs and everything comes as `DMR_DATA1`.
  The modem doesn't hear its own outbound.
- **E9, the clock.** No reference input or calibration: the slot clock and the RF synthesizer both come from the
  board's 14.7456 MHz TCXO.

### 2.3 Still to measure

Each from the site's own reports (section 6) unless said. The fetch, AT and far edges, the short LC latch, the queue
depth and the key-up are in H8-H12.

- **What moves the fetch-to-air time** (H13), and whether anything but a fill moves it back.
- **The watchdog** (E1): its timeout, and whether a write in IDLE restarts it (the simulated modem assumes so), with
  a bench job that stops polling; "N IDLE" and "N unkeyed" in the status line show it under the site.
- **The key-up** (E2): why the first slots after a key-up don't hold their phase (H12), and the transmitter's
  turn-on (the first CACH after a key-up).
- **The inbound tag** (E8): "it heard N inbound: N in the receiver's timeslot, N in the other" and the range "after
  its end" during calls; the share in the other timeslot shows where the tag moves against the receiver's slots.
- **Hearing while unkeyed** (3.10): that the modem in DMR, its transmitter stopped by `DMR_START 0`, still reports
  the inbound (a BS_Dwn_Act), and how it tags it; and how long the key-up and placing take after a wake.
- **The clock**: "its clock X ppm" over hours, against the RF offset (H7, E9).

## 3. The design

### 3.1 The grid

The receiver hears the carrier's out. Each outbound burst gives its position (48 kS/s, the receiver's sample clock)
and, from its CACH, its timeslot (TC), AT and LCSS. Modem slot m starts at `a_p + (m - a_m) * per`: a least squares
line over the last 128 bursts, its slope the slot length on the receiver's clock. The site keys the modem once and
holds it for the run, so one grid holds too: a gap in what the receiver hears doesn't end it. A new grid is the
exception path: a burst more than 2 ms off the line, or on the wrong parity, three times in a row, 2 s with nothing
heard, or the modem's status saying it unkeyed (3.4). The modem's ppm comes from a least squares fit over the whole
grid. The receiver's clock maps to the host's by the earliest arrival: host time = off + position / 48000, off the
least `now - now48 / 48000` over 2 s windows.

### 3.2 Placing the trunk's slots

The trunk's slot k is the UTC slot number, as on the SDR (tier3.md 9.4), until placed; then trunk k is modem slot
`k - d`, d even (the modem's TS1 is LCN 0), chosen once a grid is known so that the first slot written is late enough
to make. The modem's short LC count is its own (E5), so where its cycle starts is heard: the CACH with LCSS 1, before
TS1 or TS2. d puts that cycle on `k % 4 == 0` when it starts before TS1, on `k % 4 == 1` before TS2. From then on k
only goes up; a new grid places again from the next k.

### 3.3 Writing each slot

A writer thread wakes each millisecond.

- **Status.** It sends `GET_STATUS` every 250 ms while the site runs: that holds the modem in DMR (E1) and gives each
  queue's depth, the state and the transmitter (3.4).
- **Keying.** Until the grid is placed, an idle burst written on TS1 keys the modem (not `DMR_START 1`, whose hold
  would leave the queues unread for 20 slots, E2), again every 0.5 s while its status says it isn't keyed. Keyed, the
  modem holds its carrier on its own idle fill.
- **Each slot.** For the next trunk slot k it asks the controller for the burst (`rdof_t3unit_slot`; an idle burst
  when it has none, so both queues stay the host's and the carrier keyed) and writes it at `air(k) - lead`. The lead
  is `lead_idle` (132 ms) where the controller wants the AT of the CACH after slot k - 2 idle, `lead_busy` (161 ms)
  where it wants it busy: the middles of the windows measured (H8-H10: AT idle and the short LC as written 119-145 ms,
  AT busy 149-173 ms), every write before the fetch. A slot whose time to air has dropped below `lead_idle - 10 ms`
  is skipped.
- **The short LC.** Before the burst of a slot k whose CACH starts the modem's cycle (3.2), the short LC for that
  cycle goes out as `DMR_SHORTLC`, when it has changed (C_SYS_Parms carries the cycle's counter: every cycle; or
  P_SYS_Parms while a composite TSCC carries a call). The value is the controller's cycle from `k & ~3`. Written with
  slot k's burst, it is in before the modem latches it, 2.5 ms before that burst's fetch (E5), and the burst keeps the
  queues non-empty there, so the cycle isn't Null.

### 3.4 Checking where each burst went

Each burst written waits in a FIFO per timeslot. A burst heard matches the written one nearest it in bits (within
24) among those written at least 80 ms before its air time, the oldest of alike ones (a TSCC's repeats; the modem's
own fill is the host's idle burst); the ones before it are lost, and a burst that matches none is the modem's own.
For a match, e = (heard modem slot + d) - k: 0 on its slot. Alike bursts can't show a whole run shifted, so
`--hat-mark` (for measuring) makes each idle burst its own: its last 4 info bytes XORed with a number from k (the
idle message's info is fill that MSs don't read, TS 102 361-1 7.3); the report counts the matches among alike ones.

Placing flushes both queues (`DMR_ABORT` before each timeslot's first write), for what the key-up left (H12). A
timeslot runs behind (its queue holds one too many) when two in a row air a slot late, when its status depth is over
what the leads allow, or when a write to it is NAKed: `DMR_ABORT` for it goes just before its next write, which
empties its queue first (E7); the bursts that flush drops (one per slot pair it ran behind) leave the pending FIFO,
so alike ones heard after aren't matched to them. A timeslot that airs a slot pair early twice in a row gets its next
slot left unwritten, at most once every 2 s: the modem's fill there puts it back (H13). A status that says the
transmitter is off while placed (the watchdog, or a key drop) starts over: the next write keys the modem on a new
grid, placed again. The write-to-air delays of the bursts on time, the matches, the AT heard against the
controller's, the ppm and the status go in a report every 10 s, with a line per timeslot (section 6).

### 3.5 The inbound

The receiver hears the carrier's in. An inbound burst starting at position p is under trunk slot
`round((p + 60 - a_p) / per) + a_m + d` (an MS's burst starts 1.25 ms before the outbound slot's burst, tier3.md 9.1)
and goes to the controller as the SDR site's does. The receiver stays the slot reference. The modem's own reports
(E8) are a cross-check: each is matched to an inbound burst the receiver placed (within 24 bits, the nearest in
time), its tag against the timeslot of that burst's trunk slot, and its time against the burst's end (a coarse
check of the phase during calls). They also still go to the gateway's tracker, as before.

### 3.6 Exact, approximate, not done, with a receiver

| | On stock firmware |
|---|---|
| Each burst on its slot | yes, from the receiver's view of the grid (3.2-3.4; on the bench H10); a stall of the host over ~10 ms loses or delays slots, and 3.4 catches up within a few slots with one `DMR_ABORT`, or one slot unwritten when it airs early (H13) |
| The AT per slot | yes, by the write lead (E4, H9) |
| The short LC per cycle | yes when written with the cycle's first burst (E5); a write later than the latch lands a cycle late |
| The carrier held | yes, one key-up for the run: `GET_STATUS` every 250 ms and both timeslots written |
| The CACH's own fields | the modem's: TC and LCSS can't be set; its short LC cycle starts where its own count says |
| The slot grid on UTC | no: the modem's clock runs free (3.6 ppm fast, H6); the trunk's slots follow it, not UTC. A second site on another clock is fine (mqtt-net doesn't need slot sync between sites) |
| Inbound timing | approximate: placed by position (3.5), as the SDR site does; the modem's own reports a cross-check |
| The modem's queue depth | from `GET_STATUS` every 250 ms |

### 3.7 The modem alone

With no `sdr` device in the site's settings, or none open that hears the carrier, the modem gives both things the
receiver did. The writes (3.3), the leads and the flushes (3.4) are the same.

- **The slot clock** (`t3fetch.rs`). `GET_STATUS` gives each timeslot queue's free space (E6), so how many of the
  bursts written the modem has taken. A burst still queued in one reply and gone in the next was taken after the
  first poll was sent (and after it was written) and before the second reply was read: bounds that hold however late
  the host or the serial line runs. The modem takes a slot's burst 110 ms before it airs (H8), so each taken burst
  bounds the same clock; the last 32 bounds, moved onto one slot, overlap in about 1 ms. The poll goes every 2.5 ms from
  6 ms before a fetch is due to 8 ms after it, one at a time, and at least every 100 ms: about 170 a second, a fifth of
  the serial line. Its reply is timed as the port's reader gets it. The bounds lean late by half the reply's time,
  about 0.5 ms.
- **Keying.** One idle burst keys the modem (3.3), then each timeslot gets another as its queue empties, for the
  clock to be read from. The first 0.3 s of a key-up don't count (H12). The site places its slots within 2 s.
- **Where each burst went.** The bounds say which slot's fetch took it. One taken a slot pair late flushes its
  timeslot, as in 3.4. A burst taken outside its slot's bounds three times in a row, or an unkeyed status, starts a
  new grid.
- **A status that lags the fetch** (H16). Each timeslot's lag behind the fetch is learned and taken off the bounds
  that timeslot's status gives. Bursts written after a flush or skip that still read a slot pair off move it 30 ms a
  pair (later if late, earlier if early); three flushes for a queue too deep within 3 s move it 30 ms later
  (bursts on their slot between them don't count: such a board alternates the two), and the depth allowed grows with it. A host's own backlog clears with one flush and changes nothing.
  The difference between the two timeslots' lags is learned; what they share can't be told without a receiver, so the
  site's view of when each slot airs can be up to 25 ms off on such a board, every burst still on its slot. The report
  line gives each lag: `its status lags TS1 N ms, TS2 N ms`.
- **A timeslot airing a pair early** (H13) can't be told from the queues. A fill puts it back, so after every flush,
  the placing's too, the timeslot's next slot is left unwritten for the modem to fill: 2 skipped in the first report of
  each key-up.
- **The inbound.** The modem's `DMR_DATA1/2` (E8) is the site's inbound. Its trunk slot is the last one of its tag's
  timeslot whose burst can have ended by the report's time, from 10 ms before to 50 ms after
  the end. A report over 20 ms after the end counts as late in the report line: its tag is in doubt.
- **The short LC.** Where the modem's 4-CACH cycle starts isn't known (E5), so the short LC is written every 4th slot
  and a cycle can carry the one before: up to 3 slots (90 ms) late, or, written at the AT-busy lead, a
  slot early. A radio reads its fields right. The site places its slots on a 4th slot, so its first write carries a
  short LC, and when a 4th slot is skipped the next one written carries it. The Null short LC goes out for the cycle
  the modem started before the site placed its slots, and for a cycle that starts on a slot left unwritten, as nothing
  is queued then.
- **Power save** (tier3.md 3.11). A sleeping radio counts its wake frames from that slot counter, so its frames run up
  to 3 slots late. The site sends what waits for a wake frame 4 slots later than with a receiver: 1 to 5 slots after
  the radio's own frame starts, always inside its 16. The counter itself can't be exact without a modem firmware change
  (section 5, items 2 and 4).
- **Status replies late or lost.** A poll unanswered for 80 ms is given up; the next reply could be its own, so it is
  dropped and the polls start again 20 ms later. A USB serial adapter that hands bytes over every 16 ms makes the
  bounds up to 36 ms apart: the last 32 of them still overlap in under 20 ms, and the clock is read from the overlap's
  start, as the poll goes out at once and only its reply is late.
- **Before it's tuned** the modem is set idle and its status read until the transmitter is off, up to 2 s (H15); one
  that stays keyed is an error. A clean stop leaves it unkeyed.
- **A transmitter that isn't running** (H15) can show only in the slot clock: over 60 ppm off by more than the bounds
  leave open. It is measured against the host's clock and against one nothing slews, and the nearer counts, as either
  can be off by itself. Setting the modem up again ends the calls going on, so it takes two such measurements in a
  row, with no reading in both: about 1 minute at 204 ppm, 2 to 3 at 112 and 4 at 92 on the simulated modem (7, 20 and
  32 on a serial adapter that hands over bytes every 16 ms). The site says so at each, and sets the modem up again at
  most twice in a row. One that isn't running with its slot clock right would go unnoticed: the status replies say
  keyed and every burst is taken on time. Nor can a transmitter that runs into a broken amplifier or antenna be told
  from the modem's replies.
- **A modem that fails.** No status for 1.5 s counts as unkeyed. Not keyed for 4 s (it started over, or its
  settings are gone), the site sets it up again and places its slots anew, and a call going on then ends. A modem whose
  port goes away ends `rdofradio` with an error; its service starts it again.
- **The inbound AT** (H17). The modem sets the AT in its own CACH, busy while TS1's queue holds a burst. So every
  second TS1 slot that would carry only an Aloha or idle, when the controller wants the inbound AT idle, is left
  unwritten (`rdof_t3hat_gap`): the modem's own idle goes out there, its TS1 queue is empty when it builds the next
  CACH, and that CACH's AT reads idle. Never a slot whose CACH starts a short LC cycle, or a timeslot's write after a
  flush. A radio then hears an idle inbound at least every 120 ms; the control channel airs half as many Alohas, every
  answer and grant still sent. The report line counts them: `N left for the AT`. The AT in the report is worked out
  from what was queued, not heard.

With a receiver open all the same (a bench) but no `sdr` in the site's settings, the site still runs on the modem
alone, and what the receiver hears of the carrier only checks it: `a receiver heard N of ours: N off the slot the
status said, the rest A to B ms from it`, and the short LC cycles heard against those written. With
no receiver open none are read back: 0 cycles there isn't a missing short LC. `--hat-mark` makes the check sure for
idle bursts.

What's to measure on air: that check, the inbound's range after its end and its late count, the modem's answer to
170 polls a second over hours (no overflow, no IDLE), and a radio's own calls with no receiver.

### 3.8 A request the modem misheard

A modem's receiver takes a few milliseconds to settle on a lone burst. When the radio is off the modem's receive
frequency, it reads many of the first symbols one level too high (a radio above it) or too low (below), more than the
BPTC corrects. On one hotspot board, with radios about 80 Hz below and 265 Hz above its center, the site lost 23% of
the requests: 17% damaged so, and 6% the modem never reported.

With no receiver, a CSBK on the control slot whose BPTC or CRC fails is decoded a second time (`t3soft.rs`), if its
sync, slot type and color code are good. That decoder weighs each bit by its place in the burst and by the level its
symbol was read as, first for a radio above the modem's frequency, then for one below. It gives out only a C_RAND, a
C_ACKU or a BS_Dwn_Act (the wake of a sleeping TSCC, 3.10) with the standard header (LB 1, PF 0, FID 0) whose CRC is
right. The site then gets the burst as it was sent.

- A burst the usual decoder reads is never touched.
- On that board it repaired 135 of 153 damaged requests, each as a receiver beside the modem heard it. It can't help
  with one the modem doesn't report. No other board has been tested.
- Wrong contents: none in 9 million noise payloads, 30 in 6 million requests of two radios at once (the usual decoder:
  14 and 5).
- With both radios trimmed to within about 50 Hz of the right frequency, that board still damaged 91 of 1,003 requests
  and answers and never reported 17. The site repaired 87 of the 91, so 2% were lost.
- The weights are that board's. The cure is still a radio on frequency: section 6's `damaged` and `repaired` counts.
- It takes about 4 million instructions at most, once per control slot (60 ms), outside the site's lock.

### 3.9 The CW ID

The TSCC carrier is keyed all the time, so a site that must identify in CW stops the carrier for each ID. It is
optional: the `tier3` app's `cwid` (the text, such as a callsign) and `cwid_every_s` (default 600 s; config-v3.md), with
`cwid_early_s` and `cwid_sleep_s` below.

- Due `cwid_every_s` after the last ID, and at the start. The site sends it at the first time no channel has a call,
  call hang or clear, no call is queued and none of the site's packets is going (`rdof_t3unit_quiet`). A bench job
  that has the modem holds it off.
- The site pauses as for a bench job (section 1): nothing written, `DMR_START 0`. The modem goes idle (`SET_MODE`
  0), sends `SEND_CWID`, and is waited for until it stops transmitting (60 s at most). Then it is set up on the
  site's carrier again and the site places its slots anew.
- The modem answers `SEND_CWID` only to refuse it (a NAK; on air, it keyed for the ID's length with no reply), so
  the site sends it with `rdof_modem_send_cwid_unacked`: no reply in 250 ms, or an ACK, is taken. The ID counts as
  sent only once the modem's status says it transmitted (on air, it reports transmitting while it sends CW): one it
  didn't key for within 3 s of the send (lost on the way, or refused after the second) is tried again 30 s later (or
  at `cwid_every_s` less `cwid_early_s`, if that's less). A retry that fails too waits the whole period.
  The repeater and the transceiver, whose modems ACK it, still wait for the ACK.
- Radios on the site see the TSCC go for the length of the ID plus about a second. A radio hunting in that time may
  move on to another site, as for any short gap.
- `cwid_early_s` (0 by default: off) lets a quiet time from that long before the due time take the ID: with 600 and
  60, the first quiet time after 9 minutes.
- A call that starts or runs on past the due time delays the ID. The longest delay is the call timer and its hang. To
  identify within 10 minutes, set `cwid_every_s` lower by that much, or set `cwid_early_s`.
- Only a site on an MMDVM modem sends its ID this way. Any site can send it in a DMR voice call instead, with
  `cwid_mode` `dmr` ([tier3.md](tier3.md) 3.25). A site on the SDR or on split halves with `cwid` set and no `dmr` mode
  doesn't start.
- The TSCC's sleep (3.10) ends a transmission, and settles the ID it owes. As the carrier unkeys for the sleep, the ID
  goes at once if the last went `cwid_sleep_s` ago (300 s, or `cwid_every_s` if that's less; 0: always). A newer one
  covers the end, and none goes. The TSCC's notices go first, so radios know the carrier is stopping and don't hunt.
- Asleep, the carrier sends nothing, so no ID falls due. One lost at the sleep is tried again as usual, still asleep.
- Woken, the site sends no ID for 10 s: the radio that woke it gets its access answered first, as the ID would pause
  the site and place its slots anew before any Aloha.

### 3.10 The TSCC's sleep

With `services.hibernate_s` (tier3.md 3.12), the TSCC hibernates when idle. The modem alone keeps its key on its own
idle fill as long as it's polled (H1), so the site stops it:

- **Asleep.** Placed and with nothing for the carrier (the TSCC asleep, TS2 idle), the site stops writing and sends
  `DMR_START 0`. The modem plays out what it took and unkeys. The site still polls `GET_STATUS`, so the modem stays
  in DMR and its watchdog doesn't fire; an unkeyed status in DMR then isn't a modem gone down (3.7). A status in
  IDLE, or none, is: a modem that started over is set up again, still asleep. The controller runs on the wall clock.
- **The inbound asleep.** With no grid, a burst the modem reports (or the receiver hears) has no trunk slot. It goes
  to the wake check only (`rdof_t3unit_rx_wake`): a good CSBK of the site's color code wakes the TSCC. A misheard
  BS_Dwn_Act is repaired first (3.8).
- **Awake.** The next write keys the modem, and the site places its slots anew as after any key-up (3.4, 3.7: within
  2 s alone). The controller runs on the wall clock until then and sends only Alohas (`rdof_t3unit_carrier_keying`),
  so no grant goes to a carrier that isn't up. Woken by the site itself, the TSCC's lead of Alohas starts once the
  slots are placed (`rdof_t3unit_carrier_keyed`), not at the wake.
- **Off the air awake.** Paused (a CW ID, a bench job), set up again or not yet placed, the carrier is dark
  (`rdof_t3unit_carrier_dark`): the TSCC doesn't go to sleep meanwhile, as its notices would go unaired.

A radio waits longer for the TSCC after its BS_Dwn_Act on the modem than on an SDR: the placing, up to 2 s, comes
before the first Aloha. Section 2.3 lists what's still to measure.

## 4. The simulated modem

`rdof_t3hatsim` is the stock modem as section 2.2 has it, for the host tests. Its time is the host's; a frame takes
effect when its last byte is in at 115200 baud.

- Its own clock with a ppm error; keyed by a `DMR_DATA` write or `DMR_START 1` (in DMR mode), TS1 first with no CACH
  before it, the phase at that moment; slots due already are taken at once.
- Each slot taken from its timeslot's queue `fetch_s` (0.110 s as measured, H8, with 0.8 ms of spread) before its air time, its idle
  burst when empty; the CACH before it built 2.5 ms before that: the AT 1 when the other timeslot's queue holds a
  burst, the LCSS from its own never-reset count, the short LC latched at LCSS 1 (Null when both queues are empty).
- The 20-slot hold after `DMR_START 1` only; `DMR_START 0` and IDLE stop the taking, what was taken plays out, then it
  unkeys; a write while still playing out takes slots again on the same grid.
- The watchdog: IDLE 1 s after the later of the last `GET_STATUS` and entering DMR (a write in IDLE enters DMR;
  assumed: E1 doesn't say what the timer counts from then). Leaving DMR empties the queues (assumed).
- Queues of 30 bursts, the 31st NAKed with 5; `GET_STATUS` as E6; `DMR_ABORT` as E7; `GET_VERSION` and ACKs.
- What it hears (the air MSs' inbound, `--air-ms`): reported as `DMR_DATA1/2` 1 ms after the burst ends, tagged with
  the outbound timeslot it was sending 72 bits before the sync's end (TS1 unkeyed).

For the tests it can also start over (`restart()`: off the air, bursts and modes refused until a `SET_CONFIG`;
assumed), change its clock's error as it runs, and have its replies lost, late or handed over in batches.
`SET_FREQ` while keyed leaves it with nothing on the air and its clock 200 ppm off, until a `SET_FREQ` with the
transmitter off (H15; what clears it is assumed). `RDOF_SIM_HAT="keyed=0"` starts it as another run left it,
`"dead=S"` stops its transmitter alone, `"restart=S"`, `"mute=S-S"` or `"gone=S"` does the first, silences it or closes
its port, each that long after `sim-hat` starts; `"cwlost=S"` loses the next CW ID sent after S; `"idletag=2"`
tags what it hears while unkeyed TS2 (TS1 by default; a real modem's tag then is unmeasured, 2.3). `"held=MS-S"` holds the
host up between reading its two clocks, once a second from S on.

Not simulated: a bit error on the serial line, a timeslot airing a pair early (H13), how long a real modem takes to
start over, and the radio side: frequency error, deviation, a weak or colliding inbound burst.

`--mmdvm sim-hat` runs it on a socket in place of the port, and what it sends goes to the site as heard, each
position dithered by under a sample as a receiver's would be. At the end it prints its key-ups, unkeys, watchdog drops,
Null short LC cycles while written, and NAKs.

## 5. Modem firmware needs

What a change to the modem's firmware would make exact, in order of value. Each is a small addition to its DMR
duplex path; the host side for the scheduled bursts exists for the split TX half (`rdof/splitops.h`: TX_SCHED,
ALIGN, the UTC slot counter) and would be reused. Holding the key isn't among them: polling `GET_STATUS` does it (E1).

1. **Scheduled bursts (TX_SCHED).** `DMR_DATA1/2` with a slot counter: the burst goes in that slot or is dropped
   (with a count of late and early ones in `GET_STATUS`). Removes 3.3's timing and 3.4's catch-up; the host writes
   ahead by any margin.
2. **A per-slot tick, or a report of what aired.** An event per slot (the counter, the host's burst or the fill, the
   AT and LCSS of its CACH), and the counter on each inbound `DMR_DATA` (E8 has only a timeslot tag). The host then
   finds the grid and places the inbound exactly, with no fast polling (3.7), and knows the short LC's cycle.
3. **The AT per slot from the host.** A bit with each scheduled burst, on 1's counter, that sets the AT of the CACH
   after it, instead of the queue rule (E4).
4. **The short LC per cycle from the host.** `DMR_SHORTLC` with the counter of the cycle it starts (k % 4 == 0), on
   1's counter, applied exactly there, the cycle count tied to that counter; no Null short LC of its own while the host
   has given one.
5. **The slot counter on UTC (ALIGN).** The host gives a boundary time and the counter for it; the modem moves its
   slot clock to it and reports its phase. Puts the site on the UTC grid, so two sites (or a HAT and an SDR carrier at
   one site) share slot timing. Last, and coarse: the slot clock comes from integer dividers of the TCXO with no
   trim (E9), so it can only step a whole symbol (208 µs), and at 3.6 ppm it would step once a minute or so.

## 6. On the bench

The site's reports every 10 s, two lines:

- `N written, N on their slot, N late, N early, N lost, N skipped, N its own; N heard out, N in; write to air A-B
  ms; its clock X ppm; AT busy N of M, as the controller's N of M`
- `status N (N IDLE, N unkeyed, N overflow), its queues a / b deep at most; N flushed, N NAKed; it heard N inbound:
  N in the receiver's timeslot, N in the other, N unmatched, A to B ms after its end`; with no receiver, `N in time
  for their timeslot, N late, N unplaced, ...; dropped on the control slot: N damaged, N of another color code, N with
  no sync; N more repaired` (a request among the dropped gets no answer; the repaired ones, 3.8, do)

and a third, per timeslot since the last report (each window starts over):

- `TSn aired -4..+4: a b c d e, its own N, write to air A-B ms; AT 0/1 N/M; depth 0..3+ a b c d (space S-T); ...;
  short LC cycles N as written, N a cycle late, N Null, N else; N alike`

and what a radio had to decode, against its own count of CSBKs (`a receiver` lines only with one open):

- `sent TS1 N CSBKs (N Alohas), N bad, N idle, N else; TS2 ...`, `a receiver decoded TS1 ...` in the same form, and
  `a receiver hears it X Hz off (A to B), deviation D Hz (A to B), L dBFS, N sync bit errors in N of N bursts, the
  last S s after keying`. The offset is on the receiver's crystal as corrected.

"aired" counts the matched bursts two slot pairs or more early, a pair early, on their slot, a pair late, two or more
late; "depth" the status polls by queue depth, with the raw free space; the short LC cycles are joined from the
receiver's CACH rows and checked against the one written for that cycle; "alike" counts matches among alike bursts
(those can't show a run shifted). Lines also say when a timeslot's bursts move off their slot or back (at most 8 a
report) and when a slot is left unwritten (H13).

Bursts on their slot on both timeslots with the write-to-air range at the leads, the AT as the controller's, the
short LC cycles as written, no IDLE or unkeyed, and the queues 1 / 1 deep are the check. `--hat-lead` moves the
leads; `--hat-sweep FROM,TO,STEP,SECONDS[,1]` steps both leads once placed (no catch-up, both queues flushed at each
step unless the 1), a line per step in the form above, then goes back to the leads; `--hat-mark` marks idle bursts.
Both are for measuring, not left on.

## 7. Tests

- `cargo test` (`t3` feature), `t3hat::tests`: the engine on the simulated modem 3.6 ppm fast places every burst on
  its slot with the AT idle, the short LC on each cycle, one key-up held by the status polls; the short LC cycle
  before TS2; written early the AT is busy where the controller wants it; a 70 ms stall makes bursts late and one
  `DMR_ABORT` puts them back (and the bursts it flushed no longer pending, alike ones read on time); placing flushes
  both queues, catch-up on or off; a timeslot airing early gets one slot unwritten at most every 2 s; a lead sweep
  finds the fetch, AT and far edges; a host stall past the watchdog unkeys the modem and the site places again on its next
  key-up; the modem's inbound reports tagged with the trunk's timeslot; an inbound burst's slot from its position.
  The simulated modem alone: the key held while polled and dropped by the watchdog, a write keys it again; the
  20-slot hold after `DMR_START 1`; the fetch and AT edges; the short LC latch, the Null cycle and the count never
  reset; the 30-burst queue, its NAK, its free space and `DMR_ABORT`.
  With no receiver (`alone_*`), the host waking late and reading late: every burst on its slot, the AT as wanted
  and the clock within 3 ms at up to 50 ppm either way, the first slots of the key-up moved; stalls to 15 ms put
  nothing off its slot, to 60 ms skip some and leave nothing late; a slot clock that moves is found again; the watchdog;
  600 inbound bursts each placed on its slot; a fifth of the status replies lost, replies up to 0.45 s late, a serial
  adapter that batches them every 4, 8 or 16 ms; a queue filled until it NAKs; 4 hours of a clock drifting between -8
  and +8 ppm; a modem silent for 2 s. `t3ctltests`: a short LC from 1 slot early to 3 late, each page and group grant
  still inside the sleeping radio's own wake frame. `alone_each_cycle_has_a_short_lc`: whatever slot it places on and
  whatever slots a stalled host skips, no cycle carries a short LC over 3 slots old, and one is Null only where 3.7 says.
- `host-tests/test_t3soft.c` (ctest `rdof_t3soft_tests`): requests (BS_Dwn_Act among them) with the symbol errors of
  real bursts, as heard and turned over, repaired; other control blocks and noise not taken for a request. `t3soft::tests`: each code's decoder
  against every codeword.
- `host-tests/e2e_t3_hat_faults.sh` (ctest `rdofradio_e2e_t3_hat_faults`): the modem started over, silent for 5 s, and
  its port gone, each in the middle of a group call; the next call goes through, or `rdofradio` ends with an error.
  Left keyed by another run, and its transmitter not running: on the air again. Radios off its frequency, above and
  below: their requests repaired and counted, a group call goes through; damaged past repair: counted.
  The host held up between reading its two clocks: a site on the air is left alone.
- `host-tests/e2e_t3_hat_cwid.sh` (ctest `rdofradio_e2e_t3_hat_cwid`): a CW ID every 8 s on the modem alone (3.9);
  each sent from idle with no NAK, the site on the air again after it, a group call across a due ID holding that ID
  to the call's end; with `cwid_early_s` 3 and no calls, an ID every 5 s. The simulated modem NAKs `SEND_CWID`
  unless idle and unkeyed, answers nothing when it takes it, and reports transmitting while it sends. A third run has
  the first two IDs lost on the way (`RDOF_SIM_HAT_CW_LOST=2`): logged as not sent, one retry, then the usual time.
- `host-tests/e2e_t3_hat_alone.sh` (ctest `rdofradio_e2e_t3_hat_alone`): the site with no SDR, the air MSs heard
  only through the simulated modem: registration, a group and an individual call; the composite TSCC with a call on
  each slot; composite late entry; every burst's real air time against the status's. `e2e_t3_hat_bm.sh` runs the hotspot example so too.
- `host-tests/e2e_t3_hat.sh` (ctest `rdofradio_e2e_t3_hat`): `rdofradio --mmdvm sim-hat --tier3` with two MSs
  beside the air (`--air-ms`): both register, a group call and an individual call; every burst written on its slot,
  none late or lost, the AT as the controller's, the modem's clock measured; one key-up held all run (no unkey until it ends, no
  watchdog drop, no Null short LC cycle), the status with no IDLE and queues 1 / 1 deep, the placing's two flushes,
  the per-timeslot line with every burst on its slot and the short LC cycles as written, and the modem's own reports
  of the MSs' inbound all in the trunk's timeslot.

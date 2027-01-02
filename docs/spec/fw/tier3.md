# Trunked site (DMR Tier III)

Covers: what the `tier3` app is, how the site controller, the radio layer, the MQTT network and the network
services split the work, the protocol subset, the settings, the network messages, failure and isolation behavior,
the road to multi-site roaming, what is built and what isn't, and how it is tested.

Status: built and on main since 2026-11-16 (PR #9). The site runs in rdofradio on a PlutoSDR (up to four carriers
out of one SDR; two on air), on a stock duplex MMDVM modem (one carrier, [tier3-hat.md](tier3-hat.md)), on split
radios (host-tested only) and on simulated air. It has run on air with radios at two sites over the MQTT network:
registration, calls, short and packet data, power save, roaming between the sites and the other services in section
13. A site can also log in to a BrandMeister master (5.11), checked on the real master. Every radio tested runs
RadioFoundry's MS engine: no standard Tier III radio from another maker has been tried.

Sources: ETSI TS 102 361-1 (air interface), -2 (voice), -4 (trunking, V1.12.1). Clause numbers below are 361-4's
unless marked. Clean room: the ETSI text and our own MIT code only. MS authentication (6.4.8, 6.4.4.1.5) is built
(section 3.14), and the MS authenticating the site for stun, revive and kill (6.4.9.2, 6.4.10; section 3.18); the
MS authenticating the site anywhere else is not.

## 1. Goals and scope

The gateway is a standard Tier III trunked station (TS): a control channel (TSCC), payload channels, random
access, registration, group and individual calls. It is meant for standard Tier III radios; RadioFoundry radios
with its MS engine (the MS side) use it today. Sites link over the MQTT network (mqtt-net), the same network Tier II
repeaters and hotspots use; HBlink is not used.

Principles:

- **A site runs on its own.** Registration, grants and local calls need only the site's own host. The network adds
  wide-area calls, roaming and central management; losing it costs those and nothing else.
- **One network for Tier II and Tier III.** Same call messages, same topics, same router, same node presence. Tier III
  adds what it needs (registration records, call setup, the site description, provisioning) as small extensions that
  Tier II nodes can use or ignore.
- **Ready for more.** Multi-site roaming, a standby controller, more carriers and more services fit the structure
  without a rewrite (section 12).

### 1.1 Built

| Area | Built |
|---|---|
| RF layout | 2 carriers: A (SDR TX + SDR RX) carries the dedicated TSCC on TS1 and a payload channel on TS2; B (TX from the same SDR, summed into its transmit stream with each carrier at half amplitude, or from a split radio; SDR RX) carries two payload channels. 1 control slot, 3 payload slots. The controller, the radio layer, the unit and the simulator take 1-4 carriers (up to 7 payload channels), the TSCC on the first; tested with 3 and 4 on simulated air. rdofradio sends up to 4 out of one SDR (each at 1/N amplitude), or 2 with carrier B on a split half, or up to 4 each on its own split TX half (the TSCC's too) with the SDR receiving only, or up to 4 each on two radios (a split TX half and a split RX half), no SDR |
| Control channel | C_SYS_Parms short LC with a counting Common_Slot_Counter; C_ALOHA; C_BCAST Adjacent_Site (from the network), Chan_Freq (the site's own channels and its neighbors' TSCCs), Local_Time (when the clock is good), Gen_Site_Params, CallTimer_Parms, Vote_Now (with the VOTE_BLK block), Ann_WD_TSCC, MassReg (section 3.11); CACH AT driven by the controller |
| Random access | Slotted Aloha, Mask 0, Service Function from load, adaptive Backoff, NRand_Wait from settings; a response to every random access |
| Registration | Open or listed (ID sets); register, de-register, implicit registration from call requests; single-talkgroup subscription (TRGT_ADR_CNTS 01b) and a list of up to 7 by UDT upload (10b, 3.17); Reg_Accepted / Reg_Refused / Reg_Denied; MS_Not_Registered; IP connection advice (6.4.11: the MS's IPv4 address added or deleted through IPI, a setting) |
| Group voice | C_RAND, C_WACKD/C_QACKD, TV_GRANT (repeated; Late_Entry grants through the call and its hang time), BTV_GRANT for all-calls (ALLMSID, ALLMSIDL, ALLMSIDZ) and broadcast calls to a talkgroup (BCAST_SV), quasi-transmission trunking (hang time; none for broadcasts and all-calls), P_CLEAR on hang expiry, call timer or P_MAINT DISCON |
| Individual voice | C_AHOY availability check (OACSU or FOACSU, a setting), C_ACKU/C_NACKU, Call Answer, PV_GRANT, cancel (Service_Kind 1111b); supplementary user data for this and group calls at the site (3.21) |
| Full-duplex individual voice | Service_Kind 1010b (6.6.9): radio check, a whole carrier in offset timing, a PV_GRANT_DX to each party, each party's inbound repeated on the other's slot; local calls; a setting, off by default (section 3.13) |
| Queueing | One queue by priority (emergency first, then PRIORTY_SV, then age); C_QACKD; SYSbusy_Refused when full |
| Authentication | MS authentication (6.4.8): a challenge at registration (6.4.4.1.5) for MSs with a key, or every MS; an authentication poll on command; the 6.4.8 algorithm with the PSN; keys from `cfg/ms` (section 3.14). The MS authenticating the site only for stun, revive and kill (3.18) |
| Emergency | Emergency group calls (the emergency call timer, the Emergency flag in grants; an emergency request on an open call upgrades it); pre-emption of a running call when no channel is free (6.4.14.3.1), with the Reverse Channel cease command (6.4.15, table 6.32) to its talker; a setting, off by default (section 3.9). The emergency alarm and its cancel (status 126 and 124, 6.6.6.3) through status delivery |
| Status and the emergency alarm | The Status Transport Service (6.6.6.1, 6.6.6.2) delivered as short data (section 3.15): to an MS (C_AHOY, its C_ACKU or C_NACKU mirrored), a talkgroup or the TSCC, stored while the called MS is busy, polling; the emergency alarm and its cancel (6.6.6.3) under the MS's emergency provisioning; an `activity` `status` event (section 3.10) |
| Mass re-registration | MassReg (6.4.5): all MSs or one, on command (`mass_reg`) or at start, repeated inside its Reg_Window (section 3.11) |
| TSCC modes | C_MOVE on command (all MSs or one, to another TSCC's logical channel, or to an adjacent site's TSCC by its frequencies in the MBC form); the asynchronous (hibernating) TSCC, woken by BS_Dwn_Act or any good inbound block; a setting, off by default (section 3.12); the composite TSCC (its slot carries a call when every payload channel is busy, P_SYS_Parms with Payload Channel Type 1 meanwhile; a setting, off by default, section 3.19) |
| Power save | PowerSave_RQ in registration, PowerSave_Offset in the C_ACKD (6.4.7.2.1); C_AHOYs, packet data checks, group grants and UDT downloads to a sleeping MS held for its wake frame (the caller of a held poll gets C_WACKD); a setting, off by default (section 3.11) |
| Short data | UDT short data on the TSCC both ways (C_UDTHD/C_UDTHU, 1-4 rate 1/2 blocks, up to 46 octets), stored and forwarded MS to MS, MS to talkgroup, MS to site and site to MS; status messages, status polling and UDT short data polling; across sites in mqtt-net's `sdata` item, UDT polls included (3.15, 5.9) |
| Packet data | Individual and talkgroup packet data calls (C_RAND 0010b/0011b): the availability check (C_AHOY 0010b), PD_GRANT/TD_GRANT single or multi-item, the payload channel in data mode (each data burst repeated), confirmed and unconfirmed data at rate 1/2, 3/4 and 1 (the MS simulator's selective retry: SACK, C_RDATA, F = 0 resends), data hang time and clearing; MS to MS, MS to talkgroup, MS to the site's IP gateway (TSI, its data ID or IPI, with the IP address upload to IPI: 6.6.3.2.4) and the gateway's replies down (3.16); across sites over mqtt-net to an MS registered at another site (the check there through the setup) and to the sites that carry a `wide_tg` talkgroup, a whole message at a time, and the gateway's replies to an MS at another site (5.10) |
| Talkgroup lists | Registration with a talkgroup subscription/attachment list (C_AHOY from TATTSI, the Address Format upload, one Response_Info bit per talkgroup); DGNA from an MS (C_AHOY from DGNAI, C_DGNAHU then C_DGNAHD) or from the site, both modes; the site carries the talkgroups either list holds (3.17) |
| Supplementary services | Stun and revive from the site (C_AHOY from STUNI; a stunned MS gets no user services), with or without the MS authenticating the TSCC (C_ACKVIT, C_ACKD Authentication_Response); kill (from KILLI, always authenticated); the Ambient Listening Service between MSs at the site (a setting); call diversion of voice, packet data, short data and status to an MS or a talkgroup, set, cleared and canceled by the recipient, the caller told the diverted address (3.18) |
| Transmit interrupt | A listener's payload interrupt of a group or individual call (status 125), the ALS caller's end of the call (status 123) and the call timer de-key (6.4.14.3.2-6.4.14.3.4): C_ACKD or C_NACKD from TSI, the RC cease command to the talker, then P_PROTECT(EN_PTT_ONE_MS) to the interrupter or P_CLEAR; a setting, off by default (section 3.20) |
| Phone calls | Telephone interconnect through PSTNI (6.6.2.1.2, 6.6.1.4.1.2): an MS dials (C_RAND to PSTNI, the C_AHOY for the digits, their BCD upload, C_WACKD, C_ACKD(MS_Alerting) while it rings, the PV_GRANT), calls from the line to an MS (named by the SIP URI, a setting, or dialed by DTMF), half duplex on a payload channel; rdofradio's line: a SIP account (digest, INVITE/CANCEL/BYE both ways, G.711 RTP, RFC 4733 in, the MS's ID as the caller) and a network vocoder (DVSI's AMBE-3000 packets over UDP); up to `max_calls` calls at once (1 to 4); off by default (section 3.23) |
| Refusals | C_NACKD(Not_Supported) for every other Service_Kind; Called_Party_Busy, Called_Group_Not_Allowed, Perm_User_Refused as provisioning says |
| Network | Wide-area group calls both ways; individual calls across sites with an availability check over the network; Tier II to Tier III and back; registration records; site description; provisioning from the manager, cached at the site |
| Services | The site controller (Rust, in RFG), the radio layer (C, in RFG), the router's additions, the manager and its dashboard (Python, network services), the MS simulator |
| Tests | Rust unit and scenario tests with the simulated air, C host tests of the radio layer and the network messages, a whole-system run with simulated radios over a real broker |

### 1.2 Later (the design leaves room; nothing here is built)

Multi-part packet data (extended addresses through gateways), dual-slot (HI_RATE) data,
short data to gateways (extended addresses, supplementary data), a second TSCC, TSCCAS (section 3.12
says why), DGNA across sites for the site's records (a roaming MS's dynamic talkgroups), ALS from the site,
transmit interrupt from a gateway or the network (3.20), call
diversion to gateways or across sites, gateways other than the PSTN's (PABX, dispatcher), full-duplex phone calls
(PSTNDI, 3.23.8), phone calls to an MS at another site, duplex calls over the
network and duplex packet data, trunking on the W12 (the LR2021 can't stay keyed: slot-timing.md),
encryption beyond pass-through.

Two carriers out of one SDR, now built (9.4), were tried first on the Pluto (2026-11-06, with fixed test signals, not
the site): two DMR BS
carriers 125 kHz apart, each idle bursts with the CACH on both slots, summed in software and sent on TX1 (2.4 MS/s,
the LO between them, each at half amplitude), both decoded on the SDR bench with no bit errors beyond the single
carrier's, 6 dB down each; intermodulation stayed under the bench receiver's floor, about 22 dB below the carriers,
so the true level is unmeasured. The AD9363's second chain (TX2, same LO) took its own stream (DMA channels 2 and 3)
in 2R2T mode, but its port isn't cabled to the bench, so it wasn't heard. Either way works for a two-carrier site:
rdofradio uses one chain, the simplest; two chains would keep each carrier on its own amplifier.

## 2. Architecture

```
              site (one host: Pluto + split radio)                    network services (anywhere)
 +-------------------------------------------------------+       +-------------------------------+
 |  radio layer (C)              site controller (Rust)  |       |  router (pc routing, where)   |
 |  SDR modem slot hook  <---->  rdof_t3 (sans-IO):      |       |  manager (provisioning, cmd)  |
 |  payload channels             registration, access,   |       |  dashboard (web)              |
 |  split radio (carrier B)      calls, queue, grants,   |       +---------------^---------------+
 |  burst/CACH/FEC               TSCC schedule, timers   |                       |
 |        |                              |               |              backbone broker
 |        +------ mqtt-net (C) ----------+               |                       |
 |                    |                                  |                       |
 |              site broker (optional, bridged) ---------+-----------------------+
 +-------------------------------------------------------+
```

| Part | Language, where | Does |
|---|---|---|
| Site controller | Rust, `rust/src/t3*.rs` (the `t3` feature of `rdof_rust`), C API `rdof/t3.h` | Every Tier III decision. No I/O, no allocation, no clock of its own: the caller feeds it PDUs, voice activity, network events and time; it returns what to send per slot and events to act on. Runs in rdofradio now; built `no_std` so a board can run it later |
| Radio layer | Rust, `rust/src/t3rf.rs` (portable) and `t3split.rs` (carrier B's split), + `sdr/cli/rdofradio_t3.c` | Burst building and parsing (BPTC, CRC masks, slot type, sync, CACH, short LC), the per-slot hook into the SDR modem, the payload channels (local repeat, network voice in, idle, the controller's payload PDUs), the split radio for carrier B, the receive path from the SDR's channels |
| Network side of the site | C, `common/src/mqttnet.c` and rdofradio; the unit that joins it to the controller and the radio layer is Rust, `rust/src/t3unit.rs` (C API `rdof/t3unit.h`) | mqtt-net as today, plus the setup item, registration records, the trunk part of `info` and `status`, provisioning topics and their cache |
| MS simulator | Rust, `rust/src/t3ms.rs`, `t3air.rs` | Simulated radios that follow 361-4 (hunt omitted, access, registration, calls, answers), and a slot-exact air model with collisions. Used by the Rust tests, the C tests, and rdofradio's `--sim-air` |
| Router | Python, network services | As today, plus location from registration records and an early refusal for an unknown called party |
| Manager | Python, network services | The provisioning source of truth: network identity, sites, talkgroups, radios, permissions, timers. Publishes retained `cfg` topics; sends commands; serves the dashboard and a small REST API |
| Dashboard | HTML + JS served by the manager | Nodes, sites and their channels live, registrations, calls, last heard, router counters, provisioning editor |

Why Rust for the controller: new logic in RFG is Rust; the controller is pure state machines over
fixed tables, which `no_std` Rust does well, and the same crate holds the MS simulator so the PDU codec exists once.
The radio layer is Rust too; the FEC, the voice regeneration and the split code it drives stay C, and it calls them.

The controller works on PDU bodies (the 10 info bytes of a CSBK, MBC or UDT block, before the CRC) and short LC
values (28 bits, before the CRC-8). The radio layer adds and checks CRCs, BPTC, slot types, syncs and the CACH. So
the Rust has no C dependencies and its tests run with `cargo test`.

## 3. Protocol subset and choices

### 3.1 Identity and channels

| Item | Choice |
|---|---|
| C_SYScode | MODEL, NET, SITE, PAR from the provisioning (manager, else settings). One network = one MODEL + NET; each site its SITE. PAR 11b (A and B) by default |
| DMRLA / SYS_AREA | Setting `area_bits` (default: all SITE bits, so every site is its own registration area) |
| Logical channel numbers | Each carrier's `chan` (1..4094) in the settings; grants use single-block CSBKs with that number. LCN 0 = TS1, 1 = TS2 |
| Channel plan | One plan for the network: each logical number names one frequency pair at every site. The MS must know it: programmed in the radio, or learned from the C_BCAST Chan_Freq broadcasts (MBC + BC_AP with absolute Tx/Rx per channel), sent every `chan_freq_s` (default 10 s) for each of the site's carriers and each neighbor's TSCC channel (section 3.11) |
| Color code | One CC for the site (strategy (c), 6.2.1.3: payload channels use the TSCC's CC). Inbound payload PDUs with another CC are dropped |
| Timing | Aligned TSCC (Offset 0). Site Timeslot Synchronization 0: carrier B's split radio is aligned only to 1-2 ms, so payload channels send idles for 4 CACH before the MS's first sync opportunity (6.6.1.6.2.2) |
| Version | 100b (1.11.1, the latest code; V1.12.1 has none of its own) |
| Active_Connection | 1 while the backbone (mqtt-net) is connected, else 0 |

### 3.2 The control channel schedule

Carrier A TS1 sends a CSBK or MBC block every slot (every 60 ms). The controller picks, in order:

1. A response that is due: an acknowledgment, a C_AHOY, an initial grant (each initial grant twice, in consecutive
   TSCC slots).
2. The continuation block of an MBC already started.
3. A grant repeat that is due: every `grant_every_s` (default 1.2 s) per active call, with Late_Entry = 1, through
   the call and its hang time, until P_CLEAR (6.6.2.4.1, "while a call is active"; the captured site sends them up
   to P_CLEAR). For a while (69c77db6) none went out in the hang: a radio on the bench re-followed a finished call
   from one (2026-11-13). The likely cause is on the radio's side: it took the idle bursts of the hang for a dead
   channel, left early, and then followed the call's next Late_Entry grant back (inferred from its code, not seen on
   air). The hang now carries terminators (3.5), and an MS that counts them as activity stays to P_CLEAR.
   With the call timers broadcast, a Late_Entry grant (one a call every 6 s at most, for the TSCC's other blocks)
   and each grant again to a party that asks go between CallTimer_Parms with the time the call has left and the
   site's own, with nothing else between them (an Aloha at most; the TSCC's slot isn't lent meanwhile): an MS fixes
   its call timer at its grant, so a late entrant's ends with the call's and no new call's grant takes the short
   one (6.6.2.4.2). The time left rounds up: the late entrant's timer ending first would end the call for all with
   its P_MAINT; the site's P_CLEAR ends it instead. The site's own go once more a second later, for an idle MS
   that missed the one after the grant; with under 5 s left there is no sequence (the late entrant's timer outlasts
   the call, and P_CLEAR ends it). A sequence cut short (the site withdrawn) sends the site's own timers at the next
   chance. Test: `late_entrants_timer_ends_with_the_call` (rust t3tests).
4. A broadcast that is due: MassReg while one runs, CallTimer_Parms every `call_timers_s`, Vote_Now per neighbor
   every `vote_now_s`, Ann_WD_TSCC every `ann_tscc_s` (section 3.11; all off by default), Adjacent_Site per neighbor
   every `adjacent_s` (default 5 s), Chan_Freq every `chan_freq_s` (the site's carriers and the neighbors' TSCC
   channels in one rotation), Local_Time every `local_time_s` (default 6 s)
   when the clock is synchronized, Gen_Site_Params every 10 s.

   Local_Time (7.2.19.4) carries the local day, month, time of day, weekday and the offset from UTC (to 15 minutes,
   up to 14 hours). rdofradio sends it only while the host's clock is UTC to half a second: the OS's NTP says so
   (`ntp_adjtime`: its estimated error, and its maximum error, which grows while no server answers, within 1.5 s),
   or netclock, which sets the OS clock (`--set-os-clock`), does by its own estimate (from a server or the
   browser), with the OS clock following it. Neither: no Local_Time, rather than a wrong time. The local time and
   offset come from `time_zone` (config-v3.md §2), daylight saving time included, checked each second; a zone name
   the OS has no file for (the C library would take it as UTC) means no Local_Time either. On the UTC
   slot grid each block says its own slot's start time, so a radio reads it to within a slot (while carrier 1's
   slots start within 50 ms of the grid: one placed on the host's own time steers there slowly after NTP steps the
   clock); otherwise it says the host clock's time when it is built, a few slots before it airs. rdofradio logs the clock state when it changes
   (`Local_Time: UTC-06:00, ...`). Tests: `local_time_follows_the_clock` (rust t3tests), `e2e_t3_local_time.sh`.
5. C_ALOHA, Mask 0, address ADRNULL.

At least one C_ALOHA goes out every 4 TSCC slots whatever else is due (an MS waits for an Aloha before it accesses,
6.2.1.3).

CACH on carrier A: TC alternates; the short LC is C_SYS_Parms (SLCO 0010b) with the Common_Slot_Counter, which
advances every 4 slots; Reg matches C_ALOHA. AT = 1 in the CACH before the inbound slot where a solicited response
is expected (after C_AHOY, after a response that solicits), else 0. With aligned timing that is the CACH right after
the TSCC's TS1 burst (its TC names TS2): 361-1 table 5.1 pairs outbound TS1 with inbound TS2 in one logical channel,
and 4.5 / figure 4.8 tie a CACH to the inbound slot its TC names; 361-4 6.2.1.1.3 puts the AT in "the CACH
following" the Aloha or the soliciting PDU. A standard site's TSCC on air agrees (RadioMax capture, 80 k bursts:
after an Aloha that CACH said idle 97% of the time; after a soliciting PDU, busy). The CACH before TS1 carries TS2's
inbound: busy while a call holds TS2. Carrier B, payload only, sends P_SYS_Parms
(SLCO 0011b) while either slot is active and Activity Update otherwise; when both slots are idle and the split
radio's call ends, carrier B unkeys.

Carrier A TS2 when not a payload channel: idle bursts (4.8: the other slot may be idle; an MS takes nothing from it).

### 3.3 Random access

- NRand_Wait from settings (default 6, as the RadioMax reference: 6 frames, 360 ms). The site controller is in the
  same process as the radio layer, so it answers within 3-5 frames (inbound decode about 60 ms, outbound lead about
  1 slot plus the front end's buffer, about 100 ms on the Pluto). A request it can't settle at once gets C_WACKD.
- NWait 0 means the answer comes in the TDMA frame after the access (6.2.1.1.5), so with NWait 6 it may come as
  late as 7 frames, 14 slots, after the access. An MS should wait that long before it sends again.
- The site logs each C_RAND it takes when the radio layer gives its inbound slot: the slot (last six digits) and,
  when its answer goes out, how many slots on (`C_RAND from 1000001 in slot 691918: answered +6 (180 ms)`), or that
  it queued no answer (an answer later, or none). For timing random access against NRand_Wait. The site's lines
  (these, C_MOVE, commands, data) print without `-v`; `-v` adds each burst.
- Backoff adapts: the controller counts inbound random accesses and collisions (a burst with a good sync and a bad
  CRC on the TSCC inbound slot counts as one) over the last 2 s; Backoff 3 when quiet, up to 9 under load.
- Service Function: 00b normally; 11b (registration only) while the queue is full; 01b is not used yet. An
  emergency request isn't held by it. A call request that comes anyway (a radio that ignores it) gets
  C_NACKD(SYSbusy_Refused) at once, and a network group call is dropped (congestion), not queued. Test:
  `full_queue_refuses_and_holds` (rust t3tests; the sim MS holds its request until the Service Function is 00b).

### 3.4 Registration

- Policy (provisioning): `open` (any ID that asks) or `listed` (an ID set). An unlisted ID gets Reg_Denied (the
  standard's preferred refusal, 6.4.2) unless `refuse_unlisted: "refused"`.
- Requests whose REG_ADDR doesn't carry this site's C_SYScode are discarded (6.4.4.1.0).
- A registration record holds: ID, time, expiry (`reg_hold_s`, default 4 h, refreshed by any PDU from the MS),
  subscribed talkgroup (single), talkgroups learned from its calls (up to 8, most recent first). Records survive a
  restart (section 6.2). The network carries a record's subscription (and lists) while it lasts, and a talkgroup
  learned from a call for 15 minutes after the site's last call to it (a master's dynamic timer): a radio that
  called a talkgroup once doesn't keep it on the network for the 4 hours of its record.
- De-registration is answered C_ACKD(Reg_Accepted) at once (6.4.6), then the record goes.
- Implicit registration: a call request from an ID with no record makes one (4.10.2) when the policy allows the ID.
- With `require_registration` (default true) Reg = 1, and service requests from unregistered IDs get
  C_NACKD(MS_Not_Registered), and a registration demand (MassReg, Mask 24, its address, Reg_Window 1 s; 6.4.5.0)
  when no mass re-registration is under way: a standard MS needn't re-register on the NACK alone.
- A record that reaches its expiry isn't dropped at once: the site demands a registration of its MS (as above) and
  keeps the record 30 s for the answer (5 s more each time while another mass re-registration is under way). An MS
  that answers keeps its record and its subscription; one that doesn't loses it. An MS idle on the TSCC longer than
  `reg_hold_s` sends nothing the site hears, so without this its record would go and its next call would be
  refused. A registration from the MS a demand names stops that demand's repeats.
- The simulated MS (t3ms) registers by random access when a C_NACKD(MS_Not_Registered) answers it (6.4.4.1.0), and
  takes a MassReg that comes while that registration is pending as answered by it.
- List subscription (TRGT_ADR_CNTS 10b, target TATTSI): the registration is checked first, then the list comes in
  a UDT upload and the C_ACK follows it (3.17). The C_ACK, or a refusal's C_NACKD, comes from TATTSI (6.4.4.1.13.2).
- IP connection advice (6.4.11: IP_Inform 1 in the registration's Service_Options). The registration is checked as
  any; accepted, the answer is C_AHOY from IPI to the MS (6.4.11.2.1 c), Service_Options mirrored, Appended_Blocks 0,
  and the MS is registered from then. The text gives no Service_Kind for it: the site sends 0100b, as for a gateway's
  UDT upload (6.6.1.1 d), table 6.54); 1110b with the flag 0 is an authentication challenge's. The MS uploads its
  IPv4 address as for packet data (3.16: C_UDTHU, UDT_Format IP, one block, either address order). The final answer
  comes from IPI: C_ACKD(Reg_Accepted) with the PowerSave_Offset a registration's would carry (6.4.11.2.3 a), or
  C_NACKD(IP_Connection_failed) when another MS holds the address, the MS already has two, or the upload fails or is
  refused (6.4.11.1.4: registered, without the address). Reg_Dereg 0 with IP_Inform 1 deletes an address and leaves
  the MS registered (6.4.11.0 b): the same exchange, the final C_ACKD with its offset unchanged; an address it doesn't
  hold, IP_Connection_failed. An MS not registered here that deletes one, or any advice with `ip_address_upload` off
  (no IP bearer service), gets C_NACKD(IP_Connection_failed) from IPI at once (6.4.11.2.2 c). A registration whose
  talkgroup is refused (Reg_Subscription) or with a list (TATTSI) gets its usual answer and no advice. The addresses
  live with the registration record in RAM only (an MS advises again when it registers again); `Site::ip_owner`
  finds the MS that holds one. The IP gateway still routes by its own address plan.

### 3.5 Calls

Group call (talkgroup, ALLMSID):

1. C_RAND (Service_Kind 0001b). Checks: registered (if required), allowed on this talkgroup (provisioning), the
   talkgroup allowed at this site.
2. A free payload slot: TV_GRANT (BTV_GRANT for ALLMSID/ALLMSIDL/ALLMSIDZ, and for a broadcast call, BCAST_SV
   in the request: one way, 6.6.2) twice, then repeats. None free: C_QACKD and
   into the queue; queue full: C_NACKD(SYSbusy_Refused).
3. The payload channel starts sending idles at once, then repeats the inbound voice of whoever talks, and plays
   network voice for the talkgroup.
4. Hang (`hang_s`, default 3 s, TV_Hangtime) after each item; any member may talk again during it. The payload
   channel keeps sending the item's Terminator with LC (its source and destination) in every slot of the hang, AT
   busy (361-1 5.2.1.4, 361-2 5.1.1.3; the captured site sends them too); a talker that went without a terminator
   gets one from the site first. A broadcast call and an all-call have no hang: P_CLEAR follows the talker's
   terminator (361-2 5.3.3.0, 5.3.3.1 "no call hangtime is to be generated"; 361-4 6.6.1.7 makes all-calls
   broadcasts). The call ends on
   hang expiry, the call timer (`call_s`, default 300 s, T_MS-MS_TIMER), or P_MAINT DISCON: the
   payload channel sends P_CLEAR (target ALLMSI, source TSI, channel 0 = back to the TSCC), then frees. P_MAINT
   DISCON from any party clears it, as every MS sends them when its call timer runs out (6.6.2.3.1.6 b,
   6.6.2.3.2.9 c), a talkgroup call's listeners too. With `broadcast.call_timers_s` 0 the MSs run timers of their
   own, and a listener's may end the call before the site's (test: `any_partys_discon_clears_the_call`, rust
   t3ctltests). A talker
   can't hear the outbound while it transmits, so P_CLEAR goes on while inbound bursts come in, and
   `clear_repeats` more after the last one (its terminator), for every cause of the clear (6.6.2.3.1.6,
   6.6.3.3.1.5); a talker that never stops holds the channel 60 s at most (TV_Item's largest), the composite TSCC's
   lent slot 3 s (its MSs would hunt for another TSCC). A clearing channel with a talker still on it isn't taken
   as about to be free (the queue, pre-emption, the phone line's channel). Tests:
   `a_clear_held_by_a_talker_frees_nothing_soon` (rust t3ctltests),
   `p_clear_follows_the_talkers_last_burst`, `a_clear_ends_in_a_minute` (rust t3intests).
5. A new request for a talkgroup that already has a call in progress or in hang gets the same channel (a fresh
   TV_GRANT with Late_Entry 0).

Individual call:

1. C_RAND (Service_Kind 0000b). Checks as above, plus the caller's `private` permission.
2. The called ID is registered here: C_AHOY to it (source = caller, Service_Kind_Flag 0 for OACSU, 1 for FOACSU),
   repeated every 1 s up to 3 times, AT set. Meanwhile C_WACKD to the caller every 2 s (keeps its TP_Timer alive).
   - C_ACKU(Message_Accepted) (OACSU), or C_ACKU(MS_Alerting) then C_RAND(Call Answer) (FOACSU): PV_GRANT to both,
     twice, then repeats as for group calls.
   - C_NACKU: C_NACKD to the caller with the mirrored reason. No answer: C_NACKD(MSaway_Refused).
3. The called ID is registered elsewhere or not at all: a setup request goes to the network (section 5.4); the
   answer from there decides as above. Not found: C_NACKD(MSaway_Refused).
4. Cancel (C_RAND Service_Kind 1111b): C_ACKD(Message_Accepted) to the caller; C_AHOY(Service_Kind 1111b) to the
   called MS if it had answered (6.6.1.2); a network setup in flight gets a cancel.

Timers kept like the MS's: TP_Timer per pending call (`tp_s`, default 20 s), TNP_Timer for registrations (`tnp_s`,
default 10 s). On expiry the controller abandons the request.

### 3.6 Calls from the network

- Group: a talkgroup message arrives (the site subscribes to the talkgroups of its registered MSs and its static
  ones). If the talkgroup has a call on a slot, its voice goes there. Otherwise the controller grants a free slot
  (TV_GRANT, source = the network caller) and the voice plays after a 240 ms prebuffer. No free slot: queued for up
  to `net_queue_s` (default 2 s), then dropped and reported.
- Individual: a setup request for a registered MS runs the availability check and answers over the network. Plain
  private voice with no setup (from a Tier II node) for a registered MS starts an implicit setup: the AHOY and grant,
  with the voice held in the prebuffer up to 1.5 s; a failed check drops it.
- RF on a slot beats the network, as on a Tier II repeater: a network stream for a talkgroup whose local member is
  talking waits for the hang or is dropped.

### 3.7 Refusals

Every C_RAND Service_Kind other than 0000b, 0001b, 0010b, 0011b (packet data, 3.16), 0100b, 0101b, 0110b (short
data and UDT polling, 3.15), 0111b (status and polling, 3.15 and 3.10), 1000b (call diversion, 3.18), 1001b (Call
Answer), 1010b (duplex, 3.13), 1101b to DGNAI (3.17), 1110b and 1111b gets C_NACKD(Not_Supported) (4.2). Statuses 123 and 125 (transmit
interrupt) are answered from TSI as section 3.20 says: C_NACKD(Not_Supported) with the setting off (6.4.14.3.3.1,
6.4.14.3.4.2). A stunned MS's requests get
Perm_User_Refused, and requests to it MSaway_Refused (3.18). Gateway addresses (PSTNI and the rest) as targets also
get Not_Supported, TSI excepted for short data, status and packet data, IPI for packet data (its IP address
upload: 3.16), and PSTNI for an individual voice call when the site has phone calls (3.23).

### 3.8 Timers and constants (settings, under the app's `timers`)

| Key | 361-4 | Default | Range |
|---|---|---|---|
| `nrand_wait` | NRand_Wait code | 6 | 0-15 |
| `backoff_min`, `backoff_max` | Backoff codes | 3, 9 | 1-15 |
| `tp_s` | TP_Timer | 20 | 4-60 |
| `tnp_s` | TNP_Timer | 10 | 2-60 |
| `hang_s` | TV_Hangtime | 3 | 1-60 |
| `call_s` | T_MS-MS_TIMER | 300 | 1-4094 |
| `emergency_call_s` | T_EMERG_TIMER | 300 | 1-510 |
| `packet_s` | T_PACKET_TIMER: a packet data channel's call timer (6.6.3.3.1.0) | 300 | 1-2100, 0 infinity |
| `ahoy_tries`, `ahoy_every_s` | | 3, 1.0 | 1-10, 0.3-5 |
| `grant_every_s` | grant repetition | 1.2 | 0.3-10 |
| `clear_repeats` | P_CLEARs after a clearing channel's last inbound burst | 8 | 1-16 |
| `warmup_cach` | payload warm-up | 4 | 2 or 4 |
| `reg_hold_s` | registration record life | 14400 | 60-604800 |
| `queue_max`, `queue_s` | queue size, longest wait | 16, 10 | 1-16, 1-60 |
| `net_queue_s` | network call wait for a slot | 2 | 0-10 |
| `setup_s` | wait for a network setup answer | 5 | 1-30 |
| `start_grace_s` | a granted channel waits this long, past the hang, for the first voice | 2 | 0-10 |
| `sd_tries` | short data or a status to an MS: sends (each `ahoy_every_s` apart) before MSaway | 3 | 1-10 |
| `sd_repeats` | short data or a status to a talkgroup: sends | 2 | 1-10 |
| `sd_store_s` | how long short data waits for a busy MS (6.6.6.1.1.5) | 30 | 0-600 |
| `data_hang_s` | TD_Hangtime: a data channel waits this long for more after a message (6.6.3.3.1.6) | 3 | 1-60 |

The parser is `rust/src/t3cfg.rs` (`rdof/t3cfg.h`); it takes the same keys from the manager's `cfg/net` and
`cfg/node/{node}` (section 5.7).

### 3.9 Emergency calls and pre-emption

An emergency request (C_RAND with the Emergency service option) is queued ahead of everything else. Its call runs
under `emergency_call_s` (T_EMERG_TIMER) and its grants carry the Emergency flag. An emergency request for a
talkgroup whose call is already open upgrades that call: its grants carry the flag from then on. The call keeps the
timer it started with: an MS fixes its call timer at its grant and takes an emergency grant into the call it's in as
the same call (6.6.2.3.2.4), so the parties' timers and the site's end together; the emergency MS, granted late,
gets the time left (6.6.2.4.2). The call ends no later than `emergency_call_s` from the upgrade: a late entrant on a
plain Late_Entry grant fixes T_EMERG_TIMER from it, and its P_MAINT would end the call for all. Tests:
`emergency_upgrades_an_open_group_call`, `an_upgraded_call_ends_by_the_emergency_timer` (rust t3ctltests).

Pre-emption (6.4.14.3.1, "Emergency Pre-emption MS De-key"; `services.emergency_preempt`, off by default): when an
emergency call waits and no payload channel is free or already being freed, the site picks a non-emergency call and
clears it:

1. The call to clear: one in hang time first (nobody to de-key), then one whose talker is on a payload carrier, then
   the oldest. One call per waiting emergency.
2. Its talker on RF gets the Reverse Channel "cease transmission" command (RC info 0100b, table 6.32) on the other
   slot of its carrier, every 360 ms (the least the air interface allows, 361-1 5.1.5.1). The MS finishes its
   superframe, sends a terminator and stops (6.4.15).
3. Once the inbound stops, the channel sends P_CLEAR and frees; the queue gives it to the emergency call. A call
   with nobody talking, or with network voice only, is cleared at once. A talker still keyed after 3 s (an MS
   without the RC, which 6.4.14.0 asks the TS to deal with) gets P_CLEAR too, so the listeners leave, but the
   channel stays held, sending P_CLEAR, until its inbound has been quiet for 1 s (at most 60 s): 6.4.14.3.1
   connects the emergency call there only "following the cessation of inbound PDUs". While one is held, another
   call may be pre-empted for the emergency.
4. When nothing waits any more (the emergency got another channel, or was canceled), the pre-emption stops and the
   call goes on.

With pre-emption on, an emergency request is queued even when the queue is full.

The RC burst (361-1 9.1.5, B.2.2.2, B.3.12, B.3.13): 4 info bits and a CRC-7 masked with 7Ah, one Hamming
(16,11,4) row over an odd-parity row, interleaved into the 32 bits of the embedded field, with PI = 1 in the EMB.
The radio layer puts it where the alternate slot's outbound has room: voice burst F's embedded field (an embedded
RC), or an idle burst in place of its sync (a dedicated RC); never in a header, never in the burst right after a
terminator. When the talker is on the TSCC carrier's payload slot, the alternate slot is the TSCC: the controller
leaves that slot's block out and the radio sends the RC in an idle burst (a few control blocks lost a second, only
while a talker is being de-keyed). Choice: the cease command (0100b), not the cease request (0101b): 6.4.14.3.1 is a
de-key, and a request may be ignored by the MS.

### 3.10 Status and the emergency alarm

The Status Transport Service (Service_Kind 0111b, 6.6.6.1) carries a 7-bit status on the control channel. The
C_RAND has it in Service_Options (G/I, SUPED_SV, the high 5 bits) and the two bits before the Service_Kind (table
6.57); the C_AHOY to the called party has it in Service_Options_Mirror and Appended_Blocks (table 7.22, note 2).
Status 126 is the emergency alarm and 124 its cancel (6.6.6.3): an emergency without a voice call. 127 is a poll
(6.6.6.2).

A status is delivered as short data with no upload (section 3.15: to an MS here or on the network, a talkgroup, the
TSCC; stored while the called MS is busy or asleep; polling). What this section adds, for a status from an MS:

- The emergency alarm (126) only from an MS whose provisioning allows emergencies (`emergency`), else
  C_NACKD(Perm_User_Refused): the C_AHOY doesn't carry the voice call's emergency check.
- Not delivered: the transmit interrupt statuses (123, 125; 6.6.6.0), requests to the site (section 3.20). Not
  served (C_NACKD(Not_Supported)): extended addresses (the Proxy Flag). A request for supplementary data is ignored (6.6.6.1.2.1.2 a).
- Each delivered or failed status is an `activity` `status` event (mqtt-net.md section 7) with `alarm` on 126 and
  124, and the alarm goes in the log (`rust/src/t3status.rs`).

### 3.11 Announcements, mass re-registration and power save

C_BCAST, each Announcement_type (table 7.68) and what the site does with it:

| Type | Built | How |
|---|---|---|
| 0 Ann_WD_TSCC (6.7.1.1, table 7.69) | yes, off by default | the adjacent sites' TSCC channels for the MSs' hunt lists, two to a CSBK (CHNULL in the second when odd), every `ann_tscc_s` over them all; a neighbor known to be off line is withdrawn (AW_FLAG 1, color code 0). The color code is the neighbor's (its `info`'s `tscc[0].cc`; the site's own when not given). A neighbor whose channel clashes (below) is left out: the MBC form with BC_AP isn't built |
| 1 CallTimer_Parms (6.7.1.2, table 7.70) | yes, every 10 s by default | `emergency_call_s`, `packet_s`, `call_s` and `phone.call_s` as the tokens of annex A tables A.2 to A.5, the largest that doesn't pass the site's timer (so the MS's ends first); 0 s goes as infinity. No field is left 0 (the MS's own), so the MS's timers are the site's |
| 2 Vote_Now (6.7.1.3, table 7.71) | yes, off by default | each neighbor in turn within `vote_now_s`: its 14 syscode bits, Active_Connection when known, the priorities (below), CH_VOTE its TSCC's logical channel. A neighbor whose channel clashes goes as the MBC: CH_VOTE 4095 and a VN_AP block (7.2.19.3.1, table 7.72) with its color code and CdefParms (its number and frequencies, the MS's view). Then `broadcast.vote_blk` (default 6) TDMA frames, one TSCC slot each, of C_ALOHA with ADRNULL and Mask 24, which lets no MS in, so a voting MS misses nothing |
| 3 Local_Time (6.7.1.4) | yes (section 3.2) | |
| 4 MassReg (6.4.5, table 7.76) | yes | below |
| 5 Chan_Freq (6.7.1.6, table 7.78) | yes (section 3.2) | each carrier, then each neighbor's TSCC channel, in turn (below) |
| 6 Adjacent_Site (6.7.1.7, table 7.79) | yes (section 3.2) | from the network, with the priorities (below); a neighbor whose channel clashes is left out (CH_ADJ has no absolute form) |
| 7 Gen_Site_Params (6.7.1.8) | yes (section 3.2) | the hibernating flag 1 just before an asynchronous TSCC goes quiet (section 3.12); the "Reg and TG Subscription" bit 0 |
| 30, 31 manufacturer specific | no | none defined |

Neighbors' channels. An MS resolves a logical channel through its programmed plan or the Chan_Freq it has heard.
361-4 6.1.2 allows a plan that grows over the air: "new physical/logical relationships that adds to or modifies the
existing channel plan stored in MS may be broadcast on the TSCC", and 4.7.1 and annex C.1.1.1 give one plan of up to
4094 numbers. Nothing ties Chan_Freq to the sending site's own carriers (table 7.78: "Physical Channel Number of the
Channel being Announced"). So the site sends Chan_Freq for each neighbor's TSCC channel too, from the neighbor's
`info` (`tscc[0]`: `chan`, `tx_hz`, `rx_hz`), as the MS uses it (TX on the neighbor's inbound), and the MS can resolve
CH_ADJ and CH_VOTE with no plan programmed. The other way, absolute frequencies in the PDU itself (6.1.2 b), exists
for Vote_Now (CH_VOTE 4095 with VN_AP, 7.2.19.3 c) and Ann_WD_TSCC (MBC with BC_AP, 7.2.19.1), not for Adjacent_Site
(table 7.79 defines no appended block; table 7.1 lists it as a CSBK only). The site uses both, by case:

| Neighbor's TSCC channel | Chan_Freq | Adjacent_Site, Ann_WD_TSCC | Vote_Now |
|---|---|---|---|
| frequencies known, number free here | announced | logical | logical |
| frequencies not in its `info` | not announced (the MS's plan) | logical | logical |
| the number is a carrier here, or an earlier neighbor's, at the same frequencies | not announced again | logical | logical |
| clash: the number is a carrier here, or an earlier neighbor's, at other frequencies | not announced (it would change the MS's plan for the other channel); logged | left out | CH_VOTE 4095 + VN_AP |

A clash means the network's numbering isn't one plan; give each site's carriers numbers no other site uses.

Priorities (the Radiated Preference Strategy, 6.7.1.3): Vote_Now and Adjacent_Site carry a confirmed channel
priority and an adjacent channel priority. 6.7.1.3: "These fields convey the priority of the current (confirmed)
site and the priority of the adjacent site to be sampled", values per table 6.81: 1 the highest, 7 the lowest,
0 "Non-Preferred Site" (0 in both is the "No Radiated Preference Strategy"). Table 7.79 has the same two fields for
Adjacent_Site; 6.7.1.7 doesn't describe them, so the site gives them the same meaning. Confirmed: the sending site's
`broadcast.priority`; adjacent: the neighbor's, from its `info` (`trunk.priority`, 0 when not given). 6.7.1.3: "a TS
will either radiate all Vote Now Advice broadcasts with preference priorities or it shall radiate all [...] with no
preference priority": give every site of a network 1-7, or leave all at 0. Example, site 1 (chan 1 TSCC at
438.75 / 438.25, `priority` 0) and site 2 (chan 3 TSCC at 438.85 / 438.35, `priority` 3):

| Sent by | Chan_Freq (CH_ADJ: MS TX / RX MHz) | Adjacent_Site and Vote_Now: syscode MSBs, confirmed, adjacent, CH |
|---|---|---|
| Site 1 | 1: 438.25 / 438.75; 2: 438.30 / 438.80; 3: 438.35 / 438.85 | site 2's, 0, 3, 3 |
| Site 2 | 3: 438.35 / 438.85; 1: 438.25 / 438.75 | site 1's, 3, 0, 1 |

VOTE_BLK (annex A.2: "Number of TDMA frames that the TSCC withdraws random access activity after a Vote Now
Advice", 2 to 10): `broadcast.vote_blk`, default 6. A TDMA frame is 60 ms, two slots, and the TSCC has one slot of
it, so the site counts TSCC slots: 6 frames are 360 ms, as long as an MS that samples the named TSCC for 360 ms is
away. 6.7.1.3 lets only "An Aloha PDU with MS Address = ADRNULL and Mask = 24" and C_WACKD go in those slots; the site
sends the Aloha. After an MBC Vote_Now the frames start after the VN_AP block.

A C_RAND heard as a Vote_Now goes out (the MS answered an earlier Aloha) waits for the block's end. With VOTE_BLK 6
its answer comes 14 slots later: the last frame NWait 6 allows (6.2.1.1.5: the frame after the access plus NWait).
With VOTE_BLK 7 to 10 it would come too late. So when the block would hold an answer to that last frame or past it,
the site sends C_WACKD(Wait) for it in the block's first slot. The MS waits TNP_Timer (6.4.4.1.1) and doesn't send
again. The log says "C_RAND from MS in slot K: C_WACKD +N (Vote_Now block)".

Mass re-registration (6.4.5): the `mass_reg` command (mqtt-net, section 5.7; `rdof_t3_command(s, "mass_reg",
window_s, ms)`) or `services.mass_reg_at_start_s` (a restarted site has lost the records it didn't load). MassReg
with Mask 0 for all MSs, or Mask 24 and the MS's address for one, and the smallest Reg_Window (table 6.12) that
covers the time asked. Each MS registers by random access at a random time within it (the C_RAND isn't marked: an
ordinary registration). The site repeats the broadcast inside the window, so an MS that heard one ignores the
others (6.4.5.1 e): 3 times without power save; with power save once in each power save frame for the longest
cycle offered, and the window at least that long, so every sleeping MS hears one in its wake frame (6.4.5.1 f).
Window 0 cancels a mass re-registration (the pending attempts with it), repeated the same way.

Power save (6.4.7), off unless `services.power_save` is set: an MS that asks for 1:2^n (PowerSave_RQ n, 1-7) with n
up to the setting gets a PowerSave_Offset (1 to 2^n - 1, table 6.13) in Response_Info of its registration's
C_ACKD; a larger n or none gets 0 (registered, power save not available: the site doesn't refuse it). Only
Reg_Accepted carries the offset (table 7.41): a registration whose single talkgroup is refused gets 0110 0101b with
Response_Info 000 0000b (6.4.4.1.13.1) and no power save, even if it asked (the clause has PS_RQ 000b there). The offset
comes from the MS's subscribed talkgroup (else its address), so a talkgroup's members share a wake frame. PS_Counter
is the Common_Slot_Counter's 7 high bits (one power save frame is 4 counts, 480 ms; figure 6.29); the MS wakes when
PS_Counter masked to n bits equals its offset (table 6.14). A C_AHOY to a sleeping MS (an individual call, a
status, packet data's availability check, a UDT poll) and a UDT short data download to it wait for the first 8
slots of its wake frame, and the set-up time limit stretches by one cycle; the
MS is taken as awake for `services.power_save_awake_s` (the site's T_Awake, 1 s) after a PDU to or from it, so the
following C_AHOYs and the grant go at once.

A group call is a transaction to a "group of MSs" (6.4.7.1: it "shall be queued on the TSCC until the designated
power save frame has been reached"). A local group call to a talkgroup with members asleep (in power save, not
awake as above; for an all call, every MS) waits, the caller answered C_WACKD, for the first frame that all of them
wake in, early enough in it (its first 4 slots) for the grant: up to `services.power_save_group_hold_s` (default
2 s; 0 never waits). Members subscribed to one talkgroup with one PowerSave_RQ share that frame. With no such frame
in that time (members with different ratios or offsets), an emergency, a call from another site (its talker is
already talking) or a talkgroup already on a channel, the grant goes at once, and in each power save frame a call
whose talkgroup has a member asleep that wakes in it sends its Late_Entry grant repeat early in the frame, whatever
`timers.grant_every_s` is. The registration record keeps the grant (PowerSave_RQ and PowerSave_Offset; mqtt-net
`ps_rq`, `ps_off`), so a restarted site that reads its records back pages a sleeping MS in its wake frame.

### 3.12 TSCC modes: C_MOVE, the asynchronous TSCC, and what isn't built

C_MOVE (6.3.3.1 e, table 7.17): the `move` command (`rdof_t3_command(s, "move", chan, ms)`, mqtt-net `move`) sends
C_MOVE three times on the TSCC: Mask 0 for every MS, or Mask 24 and the address for one; the Reg and Backoff of
C_ALOHA; the target TSCC's logical channel (1-4094). A listening MS leaves for that channel; nothing answers. Use:
send MSs to a neighbor's TSCC before taking this one down, or one MS to another site.

To an adjacent site by its C_SYScode (`rdof_t3_command(s, "move_site", syscode, ms)`, mqtt-net `move` with `site`):
the neighbor's TSCC by its logical channel when that number names it here (section 3.11: announced in Chan_Freq,
or not a clash); by its frequencies when the number names other frequencies here, or when the neighbor has
frequencies but no number: the MBC form (7.1.1.1.3 c), Physical Channel Number 4095 in the header and the MV_AP
block (7.1.1.1.3.1, table 7.18) with the neighbor's color code and CdefParms (the MS's transmit and receive
frequencies, as in VN_AP). Both blocks go together, three times, never split by a due C_ALOHA. Not a neighbor, or
neither number nor frequencies known: refused.

The asynchronous TSCC (5.3.3, 6.1.1.2), off unless `services.hibernate_s` (T_BS_Inactive, 1-300 s) is set: with no
good inbound block on the TSCC for that long and nothing under way (no call, no request waiting, nothing to send),
the TSCC sends Gen_Site_Params with the Hibernating_Flag twice, then goes quiet: no C_ALOHA, no C_SYS_Parms in the
CACH. An MS that heard the flag doesn't hunt for want of C_ALOHA; with something to do it sends BS_Dwn_Act (361-2
7.1.2.1, table 7.5a; BS address 0: 361-4 doesn't say what a TSCC's is, so the site takes any) on the TSCC's
inbound. Any good inbound block wakes the TSCC, and so does anything the site has to send (a call from the
network, a status). Woken by the site itself, the TSCC sends only C_ALOHA for 12 slots (6 blocks, 360 ms) before
anything else, so MSs frame-sync to the outbound that just appeared (T_SyncWu, 361-1 F.1; as a repeater's key-up
lead, docs/spec/repeater.md R3.3); woken by an MS, it needs none, as the MS waits for C_ALOHA before its access.

The TSCC doesn't go to sleep while its carrier is off the air (`rdof_t3unit_carrier_dark`: a bench job or CW ID has
the front end, a modem is set up again, or its slots aren't placed yet): its notices would go unheard, and MSs that
see the TSCC go quiet without the flag hunt (6.3.3.1 c) and can't wake it. Back on the air, it stays awake
T_BS_Inactive again, so MSs that lost it meanwhile find it, and then sends the notices.

The sleep ends a transmission, so it settles the station ID that a transmission's end calls for. An ID owed as the
TSCC goes to sleep goes then if the last went `cwid_sleep_s` ago (300 s, or `cwid_every_s` if that's less), or if there
was none since the start:

- A voice CW ID (section 3.25) goes on each carrier that owes one before the notices.
- A modem's CW ID ([tier3-hat.md](tier3-hat.md) 3.9) goes right after the notices, as the carrier unkeys.

A newer last ID covers the end: the TSCC sleeps at once, and nothing is owed while it sleeps.

Each slot's output says whether the TSCC sleeps (`rdof_t3_slot_out_t.asleep`). Carrier A unkeys while it does and
the carrier's other slot is idle (`rdof_t3unit_carrier_off`), and keys again when the controller has something for
it:

- **SDR.** The modem lets its key go; the controller and the air MSs run on the wall clock meanwhile. Unkeyed, the modem can't
  number an inbound slot past its 1 s tail (repeater.md R2.6), so a burst heard then goes to
  `rdof_t3unit_rx_wake`: a good CSBK of the site's color code wakes the TSCC, and nothing else is taken from it (the
  MS sends its access again once it hears C_ALOHA). Keyed again, the modem snaps to the slot grid as at the start.
  Off the grid (no UTC map), the controller runs on from the modem's count at the wall clock's rate and the next
  key-up carries on from it. With carriers 2 to 4 on the SDR, carrier 1 stays keyed: they hold their keys and count
  their slots with it, and keyed again alone it would count anew.
- **Split TX half.** `DMR_START 0` while the carrier sleeps, `DMR_START 1` on wake, as for a payload carrier; the
  RX half numbers its slots from UTC, keyed or not. The half is dark while it isn't keyed (not yet aligned, or
  down), and a lead starts at the first slot it sends after its guard.
- **MMDVM modem.** The site stops writing and sends `DMR_START 0` (polled, the modem would hold its key on its own
  idle fill); it keeps polling, so the modem stays in DMR and reports what it hears, which goes to the wake check.
  Awake, a write keys it and the site places its slots anew, up to 2 s alone; the TSCC sends only Alohas meanwhile
  (`rdof_t3unit_carrier_keying`), and its lead starts once the slots are placed (`rdof_t3unit_carrier_keyed`).
  [tier3-hat.md](tier3-hat.md) 3.10.

Limits and trade-offs, roaming among them: [tier3-hibernate.md](tier3-hibernate.md).

Not built, and why:

- A second TSCC (6.1.1.1, 6.3.2.2.1.2-4: two TSCCs split by PAR and control category): the controller keeps one
  control channel's state (its response queue, Aloha schedule and load); a second needs a second of each and a
  rule for which MS is served where. Two sites with `par` A and B on separate carriers come close today, each its
  own controller.
- Moving the site's own TSCC to another carrier: the radio layer and the unit treat carrier A's first slot as the
  TSCC's home (its CACH, its short LC, its idle path). The composite TSCC (section 3.19) only lends that slot to a
  call and takes it back.
- TSCCAS (6.1.1.3): its content is USBD polling, which belongs to the data services (with LIP). C_ALOHA's TSCCAS
  flag stays 0.
- A withdraw that drops the carrier: `withdraw` stops the TSCC's PDUs and short LC but keys idle bursts (each TX
  path, SDR, modem and split half, takes the TSCC carrier as on unless the TSCC hibernates). An MS hunting then dwells on a carrier with
  no TSCC, as on air on 2026-11-14 (it moved on after a dwell), where a failed site would leave nothing.
- A CW ID in CW with the TSCC on the air: the modem sends CW only from idle, so the carrier stops for each ID, at a
  time with no call on the site ([tier3-hat.md](tier3-hat.md) 3.9). `cwid_mode` `dmr` (section 3.25) keeps the TSCC on
  the air, on any site.

### 3.13 Full-duplex individual calls

6.6.9, off unless `services.duplex` is true (off: C_NACKD(Not_Supported), as before). An MS asks with C_RAND,
Service_Kind 1010b (table 6.73), to another MS registered at this site:

1. The checks of an individual call (section 3.5); the called party must be local (a duplex call over mqtt-net
   would need a stream each way: not built; C_NACKD(NoReg_MSaway)), not busy, and not asked by proxy.
2. C_WACKD to the caller, then the radio check: C_AHOY with Service_Kind 1010b (6.6.9.1.4; FOACSU as set). The
   called MS's C_NACKU is mirrored, MS_Duplex_Not_Supported (0x16) among them (the caller may then try an
   ordinary individual call); C_ACKU(CallBack) gives the caller C_ACKD(CallBack).
3. Accepted: the call needs a whole carrier, both slots free, so never the TSCC's. None free: C_NACKD(SYSbusy):
   duplex requests aren't queued, and a duplex emergency doesn't pre-empt.
4. A PV_GRANT_DX (table 7.10) to each party, twice: LCN 1 to the caller (Call Direction 1), LCN 2 to the called
   MS, the partner as source. The carrier runs offset timing (361-1 5.1.1.2, table 5.1): an MS on LCN n
   transmits in inbound slot n, which is the other slot to the one it hears, so it talks and listens at once. The
   radio layer (`rdof_t3rf_duplex`, set on both channels from the channel's `RDOF_T3_F_DUPLEX` open event) reads
   the carrier's inbound slots the other way round and repeats each party's inbound on the other's outbound.
5. Each channel keeps its own talker and hang time; the call ends when both are quiet past hang time, on the
   call timer, or on either party's P_MAINT DISCON: both slots send P_CLEAR. A duplex call that pre-emption
   picks is cleared at once (its parties don't listen on the other slot, where the RC would go).

### 3.14 MS authentication

The setting `auth` (section 4): `off` (default), `registration` (an MS with a key is challenged when it registers;
one without registers as before) or `required` (every MS is challenged; one without a key is refused). Keys come
from provisioning: `cfg/ms/{id}` `auth_k` (K, 128 bits) and `psn` (24 bits, optional; section 5.7).

The algorithm (6.4.8, figure 6.30): RC4 keyed with the challenge RAND (3 bytes, most significant first) and then K;
the first 256 bytes of keystream are discarded, the next 3 are the response, XORed with the PSN when the MS has one.
Checked against 6.4.8's vectors: RAND 7A17C0h, K 0102...10h gives E8CA1Dh; with PSN 010203h, E9C81Eh. The site's
challenges are in 000000h-FFFCDFh (table 6.17), from a mixer stirred with the platform's random source at start and
the time of each challenge.

Registration (6.4.4.1.5, figure 6.20): a registration C_RAND that passes the policy checks (section 3.4) is answered
with a C_AHOY with Service_Kind 1110b, Service_Kind_Flag 0, Service_Options_Mirror = the C_RAND's Service_Options,
target the MS and source the challenge (table 6.17), with AT set for the answer. The MS answers C_ACKU with reason
Authentication Response (0100 1000b; tables 6.18, 7.42) and the response in its target address.

- A matching response: the registration goes on as without authentication (Reg_Accepted, the record); activity
  `auth_ok`.
- A wrong response: C_NACKD(Reg_Denied), an earlier record removed; activity `auth_fail`, a log line.
- C_NACKU(MSNot_Supported): under `required`, Reg_Denied as a wrong response; under `registration`, the MS
  registers; activity `auth_none`.
- No answer: the C_AHOY is sent `ahoy_tries` times, `ahoy_every_ms` apart (section 3.8); then the site gives up
  silently (the MS's TNP_Timer ends its attempt, 6.4.4.1.6); activity `auth_none`.

An authentication poll (6.4.8.2, Service_Options_Mirror 0): the command `auth` (section 5.7) challenges a
registered MS with a key. A wrong response, or MSNot_Supported under `required`, removes its registration (record
action `auth_fail`, a log line); the site sends it nothing more and the MS registers again on its next access.
A good answer is `auth_ok`, no answer or MSNot_Supported otherwise `auth_none`.

Choices:

- Up to 8 challenges run at once; with the table full, a registration gets no answer and the MS repeats it after
  its random access wait.
- A C_RAND repeated while its challenge runs (the C_AHOY or the answer was lost) gets the same challenge again.
- An MS that must be challenged can't register implicitly through a call request: it gets MS_Not_Registered.
- A poll works with `auth` `off` too, for an MS with a key.
- `auth` is a local setting: the manager's `cfg` doesn't carry it, like `services.emergency_preempt`.
- K never appears in a log, an activity event, a record or `status`. It is in the retained `cfg/ms` documents and
  in the node's provisioning cache (rdofradio writes `cfg-cache.json` with mode 0600); see section 5.8.

The MS simulator (section 11) answers SK 1110b C_AHOYs with its key (C_ACKU 0x48) or, without one,
C_NACKU(MSNot_Supported), and during a registration waits TNP_Timer for the outcome. rdofradio's `--air-ms` MSs take
their keys from the `cfg/ms` documents, at start and whenever provisioning changes.
### 3.15 Short data on the TSCC (UDT short data, status, polling)

Status delivery and polling go this way too; section 3.10 adds the emergency alarm's policy, the statuses not
served and the `status` activity.

The site stores and forwards (361-4 6.6.4, 6.6.6); the code is `rust/src/t3sdata.rs` (procedures, a part of the
controller) and `rust/src/t3udt.rs` (the UDT header and blocks). Up to 8 messages are in progress at once.

The UDT (6.5, 361-1 9.3.x): a data header (data type 6, CRC mask CCCCh) with DPF 0000b and the opcode in octet 9
(C_UDTHD 26 outbound, C_UDTHU 27 inbound), then 1-4 rate 1/2 blocks (data type 7, 12 octets each, no CRC of their
own); the last block's two last octets are the CRC-CCITT over all the data octets (361-1 B.3.8, no mask), so a
message holds up to 12n - 2 octets: 10, 22, 34 or 46. Octet 8's UAB is the blocks less one, its Pad Nibble the
format's. All blocks of a UDT go in consecutive TSCC slots, ahead of the C_ALOHA-every-4th rule.

UDT short data from an MS (C_RAND Service_Kind 0100b individual, 0101b talkgroup):

1. Checks as a call (registered or an implicit record, `ms`), then the target: an MS ID, a talkgroup the site allows,
   or TSI (the site itself). Other gateways (PSTNI, PABXI, ...; extended addresses) get Not_Supported; an MS not
   registered here with the network down gets NoregMSaway; itself, ALLMSI as an individual target, or a poll to a
   talkgroup, Not_Supported. 8 in progress: SYSbusy.
2. The upload: C_AHOY (source SDMI, target the caller, Service_Kind 0100b, Appended_Blocks the C_RAND's
   Appended_UDT_Short_Data) with AT busy; then, for each block, C_ALOHA with mask 24 and address NULL and AT busy, so
   the caller's C_UDTHU and blocks have the inbound slots to themselves (figure 6.43). One upload at a time; a
   second caller hears C_WACKD and goes next. A CRC failure or no upload: C_AHOY again (`ahoy_tries` in all), then
   C_NACKD(CRC error, 30h). A C_NACKU to the C_AHOY ends it with that reason mirrored. Supplementary data
   (SUPED_SV) isn't taken: the message goes on without it (6.6.6.1.2.1.2 a).
3. The caller hears C_WACKD (C_QACKD(Queued_busy) while the called MS is in a call) every 2 s until the end.
4. To an MS here: C_UDTHD (A = 1, source the caller, UDT_Format as uploaded) and the blocks, AT busy after the last;
   repeated every `ahoy_every_s` up to `sd_tries` times. Its C_ACKU or C_NACKU goes to the caller mirrored in C_ACKD /
   C_NACKD; no answer: C_NACKD(MSaway). No availability check first (the download with A = 1 is the check; 6.6.4.1.2
   makes it optional). A called MS in a call: the message waits up to `sd_store_s`, then C_NACKD(Called_Party_Busy).
5. To a talkgroup: C_UDTHD (A = 0) and blocks, sent `sd_repeats` times; then C_ACKD(Message_Accepted) to the caller.
   A `wide_tg` talkgroup (or ALLMSID) also goes to the network.
6. To TSI: the message is the site's (event `EV_SD`; rdofradio logs it), C_ACKD(Message_Accepted).
7. To an MS not here, the network up: mqtt-net (5.9); the far site's result comes back mirrored, none in `tnp_s`:
   C_NACKD(MSaway).
8. Cancel (C_RAND Service_Kind 1111b) while the message waits (upload, stored, on the network): C_ACKD(Message_Accepted)
   and it's dropped; during a download: Call_Cancel_Refused.

The final C_ACKD / C_NACKD goes twice (figures 6.57, 6.62).

Status (C_RAND Service_Kind 0111b; Service_Options G/I, SUPED_SV, the status's 5 MSBs; the 2 LSBs in the dependent
bits; 6.6.6.1): as short data with no upload. Delivery is C_AHOY (Service_Kind 0111b, Service_Options_Mirror G/I and
the 5 MSBs, Appended_Blocks the 2 LSBs, source the caller). An MS answers C_ACKU(MS_Accepted), mirrored; a talkgroup
doesn't answer: `sd_repeats` sends, then C_ACKD(Message_Accepted). Status 127 is a poll (6.6.6.2): the polled MS's
C_ACKU(Accepted for Status Polling, 47h) carries its status in Response_Info; the caller gets C_ACKD(47h) with it.
A status 124 or 126 from an MS is checked and reported as section 3.10 says; 123 and 125 from an MS go to transmit
interrupt (section 3.20).

UDT short data polling (C_RAND Service_Kind 0110b, 6.6.5; Service_Options the Polling Format in its 4 LSBs,
Appended_Short_Data the UDTs asked for less one):

1. The polled MS must be an individual MS registered here: a talkgroup, a gateway, itself or the Proxy Flag get
   Not_Supported, a stunned one MSaway_Refused, one that diverted its short data Div_Cause_Fail (3.18). 8 in
   progress: SYSbusy. An MS not here: NoregMSaway with no network; else the poll goes to the network (5.9, what 6),
   the caller gets C_WACKD, and the site that has the MS runs steps 2 and 3 with the caller as source. Its result
   carries the polled data back, and this site downloads it (step 4); a refusal comes back as its reason, mirrored in
   C_NACKD. No site answers within twice TNP_Timer: MSaway.
2. The site sends C_AHOY to the polled MS, source the caller (6.6.5.1.1 b): Service_Kind 0110b, Service_Options
   the C_RAND's, Appended_Blocks the C_RAND's Appended_Short_Data, AT busy, then the kept upload slots as for short
   data. One upload at a time; another in progress: C_WACKD to the caller first. A polled MS in a call: C_QACKD
   (Queued_busy) and the poll waits up to `sd_store_s`. A polled MS in power save: the C_AHOY waits for its wake
   frame, and the caller gets C_WACKD at once and every 2 s. Without it the caller repeats its C_RAND while it
   waits (an air MS sent three in a 1:4 cycle on air, 2026-11-14), and a longer cycle would use up its tries. Each
   short data C_AHOY is logged ("short data: C_AHOY ...").
3. The polled MS answers with C_UDTHU (target the caller, its own UDT_Format) and its blocks, or C_NACKU, which goes
   to the caller mirrored in C_NACKD (6.6.5.1.2 a), twice. A CRC failure or no upload: C_AHOY again (`ahoy_tries`
   in all), then C_NACKD(MSaway).
4. The data goes down to the caller: C_UDTHD (A = 1, source the polled MS, target the caller) and the blocks, every
   `ahoy_every_s` up to `sd_tries` times (6.6.5.1.3); the caller's C_ACKU or C_NACKU ends it, with no C_ACKD after
   (6.6.5.1.4). No C_WACKD during the download.

The MS engine (`t3ms`, the air MSs) polls (`rdof_t3ms_upoll`; the sim script's `upoll ID [BLOCKS]`) and answers polls
with what `rdof_t3ms_set_poll` set (the air MSs: "air MS <ID>"; `setpoll TEXT`), else C_NACKU(Recipient_Refused).

From the site (`rdof_t3_sd_send`, rdof/t3.h): UDT short data, a status or a poll to an MS or talkgroup, source TSI;
the result comes as an `EV_SD` event with the caller's tag. A UDT short data poll from the site (what 6,
`RDOF_T3_SD_UPOLL`; 6.6.5.1.5): C_AHOY from SDMI, Service_Kind 0110b, Service_Options the Polling Format,
Appended_Blocks the UDTs asked for less one, to an MS registered here; its upload (target SDMI) is the result's
data, value its UDT_Format, reason Message_Accepted; its C_NACKU is the result's reason. An MS not here goes to the
network as an MS's poll does (5.9 what 6, source SDMI): the site that has it sends the C_AHOY from SDMI, and the
data comes back in the network result. With no network, NoregMSaway; with no site answering, MSaway.

Not built: short data to gateways and extended addresses (the multi-part addressing), supplementary data, UDT polls
from a gateway other than the site's application.

Not planned: the optional availability check before an individual download or a poll (6.6.4.1.3, 6.6.5.1.2: "the
TSCC may"). A download is at most five bursts and its own repeats find an absent MS as well; a poll's C_AHOY already
asks the polled MS.

The unsolicited radio check (6.4.12; the `radio_check` command, 5.7): C_AHOY from TSI, Service_Kind 1110b,
Service_Options_Mirror 0, Service_Kind_Flag 0, Appended_Blocks 0 (table 6.27), to an MS registered here or a
talkgroup one has, sent `sd_tries` times `ahoy_every_s` apart (to a sleeping MS in its wake frame). The MS answers
C_ACKU(Message_Accepted) to TSI from its own address, whether polled by its address or a talkgroup (table 6.28); for
a talkgroup the first member's answer ends it. The log says "radio check of X: answered" (a talkgroup: "answered
by MS"), "refused" (a C_NACKU) or "no answer". The MS engine tells it from an authentication challenge (also
Service_Kind 1110b, flag 0) by its source: TSI, where a challenge's is the challenge value, below the gateways.

On a voice payload channel (`t3pcheck.rs`): when the MS is a party of an individual call (or the caller or talker
of a group call), or the talkgroup has a call open, `radio_check` sends P_AHOY there instead (6.6.2.3.1.1): table
6.42 (Service_Kind Individual Call 0000b) or 6.43 (Talkgroup Call 0001b), the other fields as table 6.27. The
`clear_ms` command is the selective clear (6.6.2.3.1.8): table 6.44 (Cancel Call 1111b, Service_Kind_Flag 0, an
MS) or 6.45 (flag 1, a talkgroup). The P_AHOY goes on the channel's own slot only while nobody talks (the hang
time, as P_PROTECT, 3.20), `sd_tries` times 360 ms apart; one at a time a channel. The MS answers P_ACKU
(MS_Accepted) to TSI on the inbound (6.6.2.3.2.1, 6.6.2.3.2.7): opcode 10 0011b (table 7.4), not C_ACKU's 10 0001b,
and the site takes only P_ACKU there (a first on-air run lost every answer to that); a selective clear then sends
it back to the TSCC, and the call goes on for the others. The members' answers to a talkgroup collide: an inbound
burst that doesn't decode counts as answered (6.6.2.3.1.1: "the TS may use the presence of the burst"); a
talkgroup's selective clear then clears the call (P_CLEAR) for any member that missed it. The log says "radio check
of X on payload: answered" ("answered by MS", "answers collided"), "no answer" or "the call ended". The site knows a
group call's caller and talker, not its listeners: a listener's radio check goes on the TSCC, where it isn't heard
(MSaway).

On a packet data channel (6.6.3.3.1.1, 6.6.3.3.1.6) the same, in the data hang time: table 6.51 (Individual Packet
Call 0010b) or 6.52 (Talkgroup Packet Call 0011b), and table 6.53 (as 6.44) for the selective clear of an MS. 361-4
has no talkgroup clear on a data channel: `clear_ms` with `tg` is refused there. A voice call is chosen before a
data call to the same talkgroup. Only a multi-item call keeps its parties on the channel after an item (6.6.3.3.2.5);
a single item's have left. The site takes any accepting reason in the P_ACKU: the tables say Message_Accepted, the
MS clauses MS_Accepted.

### 3.16 Packet data calls (361-4 6.6.3)

The code is `rust/src/t3pdata.rs` (a part of the controller, with the data header codec, the message CRCs and a
block counter the radio layer shares); the MS side is in `t3ms`. Up to 8 data calls are being set up at once.

Request (C_RAND Service_Kind 0010b individual, 0011b talkgroup; Service_Options table 6.50: EMERG, Privacy,
SUPED_SV, HI_RATE, SIMI, priority):

1. Checks as a call (registered or an implicit record, `ms`, `tg`). The called party: an MS, a talkgroup, or the
   site: TSI, the `data_gateway` ID, or IPI (the IP destination is the datagram's: 6.6.3.3, "derived from the DLL
   address"; its upload, with `ip_address_upload`, below). Other gateways (multi-part addressing, 6.6.3.2.3) get
   Not_Supported; an MS not registered here goes to the network (5.10) when the site is connected and the caller's
   `wide_private` allows, else NoregMSaway; one in a call or a data call, Called_Party_Busy; itself, Not_Supported. A
   repeat of a request being set up gets the same answer again.
2. An individual call to an MS: the availability check (6.6.3.1.4), C_AHOY (Service_Options_Mirror, Service_Kind
   0010b, source the caller, target the called), repeated every `ahoy_every_s` up to `ahoy_tries`; the caller hears
   C_WACKD every 2 s. C_ACKU(Message_Accepted) leads on (6.6.3.1.4, 6.6.3.2.6), and so does MS_Accepted (the same
   answer with the MS-sent direction bit, table 7.42); C_ACKU(CallBack) is mirrored to the caller with no channel,
   as for voice (6.6.2.2.6); another C_ACKU (MS_Alerting) doesn't accept a data call, so the check runs on to no
   answer; C_NACKU is mirrored; no answer, MSaway.
3. A channel: PD_GRANT (individual) or TD_GRANT (talkgroup), opcodes 51/52, or 55/56 when SIMI asked for a
   multi-item call (7.1.1.1.1.4, 7.1.1.1.1.5), sent twice like the voice grants; HI_RATE is always 0 (single slot:
   dual-slot data is not planned, 13.2; a HI_RATE request gets a single-slot grant). None free:
   C_QACKD(Queued_for_Resource) every 4 s; queued data calls take the channels queued voice leaves (voice first),
   `queue_s` at most, then SYSbusy. A channel already open between the same parties is granted again.
4. On the channel (361-1 9.2, 361-3): the site repeats every data header and block (data types 6, 7, 8, 10),
   regenerated with the BS sync; voice LC and late entry don't apply. The radio layer counts each message (its
   header says how many blocks follow) for the controller, which holds the channel `data_hang_s` after any burst.
5. Clearing (6.6.3.3.1.6 b): an unconfirmed single-item message ends the call once repeated (P_CLEAR about 0.5 s
   after its last block); a confirmed one, `data_hang_s` after the response (the called MS's ACK goes back through
   the repeat), and until a response comes at least 6 s after the message, whatever `data_hang_s`, so the sender's
   retry finds the channel (on air: a 3 s hang lost a radio's retries after a lost ACK); a multi-item call, `data_hang_s` after its last burst, or at once on P_MAINT DISCON; any data call
   at `packet_s` (T_PACKET_TIMER, 6.6.3.3.1.0).

The site as a party: data to TSI, the data ID or IPI goes, burst by burst, to the unit's `data` hook (rdofradio:
the IP gateway app, when the document has one: [ipgw.md](ipgw.md); a trunked site's gateway is the unit's, never the
repeater's). What the gateway sends goes down through `rdof_t3unit_data_tx`, source the site's ID: a response at
once, new data one packet at a time (rdofradio queues up to 8 behind it, in order):

- A response (the ACK of the MS's confirmed message, up to 4 bursts) goes at once on the data channel it answers,
  which a confirmed item holds 6 s for it, beside a packet that waits for a channel of its own; with no such channel
  it is dropped. It doesn't restart the channel's hang time (that runs from a received message, 6.6.3.3.1.6 b 1): an
  MS that missed it sends its message again on the channel within the hold, and the gateway answers that again.
- New data (the gateway's reply) goes on the MS's open data channel with the site only in a multi-item call. After a
  single item the MS may leave the channel at once (6.6.3.3.2.5 a to e: after its unconfirmed data, after its ACK),
  so the site asks for a channel (`rdof_t3_pd_send`: the availability check to the MS, or TD_GRANT for a talkgroup).
  While the MS is still on its channel, or on another call, the data waits, up to 20 s, until it is back on the TSCC.
  The data starts GRANT_LEAD_MS (360 ms) after the grant, once the MS is on the channel; 30 s at most in all.

(On air, 2026-11-14: the IP gateway's answers never went down. The repeater's IP gateway had started in the site's
place, and each answer failed in it; an answer that the site did put on the MS's draining channel was lost. Then a
radio missed the site's one ACK: the ACK had cut the hold to the 3 s hang, so its retry met the channel's clear, and
the ACKs to its retries waited behind the reply, which waited for the MS.) A packet
to an MS not registered here goes to the network as a `data_pdu` (5.10) when the site is connected; the site that has
the MS delivers it.

The MS simulator's side of the data (`rust/src/t3pdrate.rs`, 361-1 8.2.2, 9.2; 361-3 5.3.1, 5.4): a message in
blocks of one rate, rate 1/2 (data type 7: 12 octets a block, BPTC), rate 3/4 (8: 18, the B.2 trellis) or rate 1
(10: 24, uncoded); unconfirmed the block is all user data, confirmed its first two octets are the 7-bit serial
number and the CRC-9 (B.3.10, the rate's mask of table B.21: 0F0h, 1FFh, 10Fh), the rest data (10, 16, 22 octets);
the last block ends with the message's CRC-32 (B.3.9). The header's Blocks to Follow, pad octet count and F as 9.2.1
/ 9.2.2. Up to 127 blocks a message, the most Blocks to Follow's 7 bits allow (9.3.21): 1520 / 1266 octets at rate
1/2, 2282 / 2028 at rate 3/4, 3044 / 2790 at rate 1, unconfirmed / confirmed. Taking a confirmed message with A set
(361-3 5.4.2.2), the MS answers C_RHEAD, NI its N(S) (stop and wait): ACK (class 00b, type 001b) when every block's
CRC-9 and the CRC-32 hold; NACK (01b, 001b) when the blocks hold and the CRC-32 doesn't; SACK (10b) with C_RDATA
blocks (rate 1/2: 8 octets of retry flags, block j in octet j / 8 bit j % 8, 0 to retry, then a CRC-32; 9.2.5,
figure 8.17) when a block is bad or missing, and stays on the channel. A SACK has one C_RDATA for a message of up to
64 blocks, two for more (8.2.2.3: "flags for up to 127 blocks"), its header's Blocks to Follow 1 or 2; the sender
takes both before it sends again. 361-1 doesn't say how two split the flags or what the second's CRC covers. Choice:
the second holds blocks 64 to 126, each its own CRC-32 over its 8 flag octets (table 9.14 gives every C_RDATA a
CRC); a second whose CRC covers both blocks' 16 flag octets is taken too. The masks are two u64 (a u128 field would
make the site's, the unit's and the MSs' structs 16-aligned; their C callers give 8). The sender sends a SACK's
blocks again after a C_HEAD with F = 0, Blocks to Follow their count and the same N(S), and all of them (F = 1)
after the NACK; the receiver places each block by its serial number. Choices: N_RtryLmt (no value in 361-3) is 4
sends; with no response in 3 s (T_RspnsWait) the sender sends the whole message again (F = 1), as radios do (on air
every 3-4 s), and gives up after the fourth; a C_RDATA whose CRC
fails is ignored (the sender then times out); another NACK ends the call. The site repeats every rate alike (data
types 7, 8, 10 regenerated); its own IP gateway's handling of the rates is [ipgw.md](ipgw.md)'s.

The IP address (6.6.3.2.4 b 2; `services.ip_address_upload`, off by default): data to IPI with the Proxy Flag 0
first gets C_AHOY from IPI to the caller (6.6.3.1.2 b: Service_Kind 0010b, Service_Options_Mirror, Appended_Blocks
0), then the kept upload slots as for short data (3.15). The caller sends C_UDTHU, UDT_Format 0110b (IP), one block:
the IPv4 address in octets 0-3, 48 bits reserved (B.3.7). The site logs the address and goes on to the grant (the
datagrams carry their own addresses; the IP gateway routes by them). A C_NACKU to the C_AHOY ends the call with
C_NACKD, the reason mirrored; a damaged or missing upload gets the C_AHOY again (`ahoy_tries`), then C_NACKD(CRC
error). An upload that isn't UDT_Format IP in one block (an IPv6 address takes two): Not_Supported. The upload's
addresses differ in the text: figure 6.34 has source the MS and target IPI, 6.4.11.1.3 the other way round; both are
taken. Off, data to IPI is granted at once (as before; 6.6.3.1.2 ties the upload to the Proxy Flag, so a radio that
sends Proxy 0 may not expect it).

Choices where 361-4 leaves them open: the TS polls MSs on a data channel (P_AHOY radio check, 6.6.3.3.1.1) only
when asked (`radio_check`, 3.15), and doesn't share a data channel between calls; supplementary data (SUPED_SV) is
abandoned (6.6.3.2.2 a); a new data call to an MS on a data channel waits as busy rather than joining it.

Not built: multi-part calls through PSTNI, PABXI, LINEI and DISPATI (dialed digits), IPv6 addresses (here and in IP
connection advice, 3.4), supplementary data, dual-slot data, the P_AHOY radio check and selective clear on a data
channel.

### 3.17 Talkgroup lists: subscription by upload and DGNA (361-4 6.4.4.1.13.2, 6.6.8)

The code is `rust/src/t3tglist.rs` (what the lists leave) on top of the short data transactions of 3.15 (the upload,
the download, the final acknowledgement); the MS side is in `t3ms`. Both carry the Address Format (B.3.2): octet 0
reserved and the One-key flag, then 24-bit addresses, 3 in one block, 7 in two, 11 in three, 15 in four, the
unused ones ADRNULL.

Registration with a list (6.4.4.1.13.2, figure 6.25): C_RAND Registration, TRGT_ADR_CNTS 10b, target TATTSI,
Appended_UDT_Short_Data the blocks less one.

1. The registration is checked as any (3.4); refused, C_NACKD(Reg_Denied or Reg_Refused) from TATTSI.
2. Accepted: C_AHOY (table 6.11: Service_Options_Mirror, Service_Kind_Flag 1, ALS 0, G/I 0, Appended_Blocks as
   asked, Service_Kind 1110b, source TATTSI), then the inbound slots kept for the upload as for short data (C_ALOHA
   mask 24, AT busy). The MS sends C_UDTHU (target TATTSI, A = 0, SF = 1, UDT_Format 0001b) and the blocks.
3. Each of ADDRESS1-7 is checked against `tg` (not a gateway or an all-call). C_ACKD once, source TATTSI:
   Reg_Accepted with Response_Info 1111111b when every address sent (ADRNULL aside) is taken ("This is true
   regardless of the number of Subscription/Attachment TGs the MS has sent"), else 0110 0101b (registration accepted,
   subscription) with one bit per address, ADDRESS1 the MSB (table 6.10), 1 accepted, 0 refused. An ADRNULL's bit is
   0 ("For an address where MS sent an ADRNULL the response shall be 0"), and so is the bit of a position the upload
   doesn't carry (a one-block list holds three; the text doesn't say, 0 matches the ADRNULL rule). The clause allows
   Reg_Accepted or 0110 0101b with 1111111b for all accepted; the site sends Reg_Accepted, the reason 6.4.4.1.2
   names as success. Its 1111111b is the pattern 6.4.4.1.13.2 asks of either reason; table 7.41's PowerSave_Offset
   for Reg_Accepted applies to a request that invokes power save, which a list registration can't (PS_RQ 000b).
4. The list replaces the MS's last list and its single subscription; a single subscription (01b) or ADRNULL
   replaces the list; deregistration or the record's expiry drops it. No upload (`ahoy_tries` asks, `tnp_s` at
   most) or a refused one: the registration stands, Response_Info 0 (the list refused).

DGNA (6.6.8, figure 6.67), only to an individual MS:

1. From an MS: C_RAND Service_Kind 1101b to DGNAI, SUPED_VAL the blocks less one. Without `dgna_from_ms`,
   C_NACKD(Not_Supported) from DGNAI. Else C_AHOY from DGNAI (Service_Kind 1101b, 6.6.8.2.1 c), the upload slots,
   and C_DGNAHU (opcode 37, target the called MS, A = 1, UDT_Format 0001b DGNA_Address or 1010b DGNA_Alias).
2. Checked: the called party an MS (not a talkgroup, a gateway, the site or the caller: Not_Supported), every
   address ADRNULL or in `tg` (else Called_Group_Not_Allowed), another format Not_Supported, a stunned called MS
   MSaway_Refused (6.4.9.0: it may not receive user services). Then as UDT short data
   to an MS (3.15): C_WACKD to the caller, stored while the called MS is busy, C_DGNAHD (opcode 36, table 6.69,
   A = 1, the blocks as they came) repeated up to `sd_tries`, the called MS's C_ACKU mirrored in C_ACKD to the
   caller (MS_Accepted, 6.6.8.2.3); not registered here, through the network (`sdata`, what 4) or NoregMSaway.
3. From the site (`rdof_t3_sd_send`, what `RDOF_T3_SD_DGNA`): only the outbound phase (6.6.8.3.1), source DGNAI
   unless the app names one; the result comes as an EV_SD result.
4. When the called MS takes it (MS_Accepted), the site keeps what it now holds: DGNA_Address replaces the fifteen,
   DGNA_Alias sets the sixteenth unless its address is one of the fifteen (6.6.8.1); all ADRNULL clears them.

What the site keeps: a table of 64 MSs (the list's 7 and DGNA's 16 talkgroups each), apart from the registration
record (its format and the network's records don't change). The site carries every talkgroup a registered MS
holds in either (its network subscriptions, 5.5). Full table: a new list is refused (0110 0101b, Response_Info
000 0000b: "The TSCC may accept the registration but send Response_Info = 000 0000"), a DGNA
result isn't kept (logged). An MS that roams re-registers with its list at the new site; its dynamic talkgroups
aren't carried with its record (1.2).

Choices where 361-4 leaves them open: the registration is validated before the list is asked for; the final C_ACK's
source is TATTSI, as the refusal's; the One-key flag and alias text pass through unread.

### 3.18 Supplementary services: stun/revive/kill, ambient listening, call diversion (361-4 6.4.9, 6.4.10, 6.6.2.6, 6.6.7)

The code is `rust/src/t3supp.rs` (a child of t3site; the diversion upload and the notice go through the short data
transactions of 3.15); the MS side is in `t3ms`. Results come as `EV_ACTIVITY` kind `ACT_SUPP` (7): op 1 stun,
2 revive, 3 divert, 4 divert cleared, 5 kill; src the MS, dst STUNI, KILLI or the address, reason the air reason
(an ACK reason done: 0x60 or 0x44; 0x14 the MS refused the site's authentication response; 0x20 no key to answer
its challenge; 0x25 no answer; the MS's NACK reason otherwise).

Stun, revive and kill, from the site only (the `stun` / `revive` / `kill` commands, `rdof_t3_command`; in 361-4 only
the TSCC's gateways STUNI and KILLI do it):

1. C_AHOY (table 6.19): Service_Options_Mirror 0, Service_Kind_Flag 0 stun / 1 revive, ALS 0, G/I 0, no blocks,
   Service_Kind 1101b, target the MS, source STUNI. Kill (table 6.23): the same with Service_Kind_Flag 0, source
   KILLI. Sent every `ahoy_every_ms` up to `ahoy_tries` times, AT set.
2. Without authentication (6.4.9.1): C_ACKU to STUNI with any ACK reason (Message_Accepted in the text, 0x60;
   MS_Accepted, 0x44, taken too): done. C_NACKU (MSNot_Supported, or any refusal): reported, nothing kept. No
   answer: reported as MSaway_Refused.
3. With authentication (6.4.9.2, 6.4.10; kill always): the MS answers C_ACKVIT (opcode 30, table 7.26;
   tables 6.21 / 6.25: Service_Options_Mirror 0, the C_AHOY's Service_Kind_Flag, Service_Kind 1101b, target its
   challenge, source the MS). The site computes the response with the registration's algorithm (3.14: RC4 keyed
   with the challenge and the MS's K, XORed with its PSN when provisioned) and sends C_ACKD (tables 6.20 / 6.24):
   Response_Info as any C_ACKD (G/I 0, Response_Check), reason Authentication_Response 0110 0100b, target the MS,
   source the response; AT set. It repeats that C_ACKD every `ahoy_every_ms` up to `ahoy_tries` times while no
   final answer comes (6.4.9.2.0 c: "The TSCC may repeat step C"); a repeated C_ACKVIT gets the response at once.
   The final answer, to STUNI or KILLI: C_ACKU (MS_Accepted per tables 6.22 / 6.26; Message_Accepted per the
   text; both taken) done; C_NACKU(Recipient_Refused) the MS refused the response; none: MSaway_Refused (for a
   kill, logged as "may be killed", 6.4.10.0 note). No key for the MS at the site: no C_ACKD, the job ends
   (Not_Supported). `kill` needs a key for the MS (false without one).
4. The site keeps a stunned MS (32 at most) until revived. A stunned MS "may not request nor receive any user
   initiated services" (6.4.9): its requests get C_NACKD(Perm_User_Refused), cancel excepted; individual calls,
   short data, statuses, packet data and DGNA from an MS to it get MSaway_Refused (it wouldn't answer the check).
   Registration stays. The state is in RAM only: a restart forgets it (the MS stays stunned until revived).
5. A killed MS's registration record is removed (deregistration) and it is no longer kept stunned.

Ambient Listening Service (6.6.2.6), only with `ambient_listening`:

1. C_RAND individual voice with ALS_SERV 1 (table 6.40: the dependent bits are SUPED_VAL, ALS_SERV, reserved).
   Without the setting, C_NACKD(Not_Supported). The called MS at another site: the network setup request carries
   the `als` flag (mqtt-net.md 9.4, `SETUP_F_ALS`; never with `foacsu`). That site refuses it (Not_Supported) without
   the setting, else sends table 6.46's radio check (step 2) and grants it; its MS's C_NACKU(MSNot_Supported) comes
   back as Not_Supported. Both sites mark their channel ALS, so the termination works from either (3.20).
2. As an OACSU individual call (3.5), but the radio check is table 6.46: Service_Options_Mirror 0, Service_Kind_Flag
   0, ALS_SERV 1, Service_Kind 0000b, source the caller. C_ACKU(Message_Accepted) goes on to the grant;
   C_NACKU(MSNot_Supported) is mirrored to the caller. The grant carries nothing of ALS (6.6.2.6.2 note).
3. On the payload channel the called MS transmits for T_ALS (an MS timer) and ends with P_MAINT DISCON; the site
   clears the call as any. The caller may end it sooner with status 123 to the called MS (6.4.14.3.4) when
   `services.transmit_interrupt` is on (section 3.20); off, it gets C_NACKD(Not_Supported) from TSI ("If Transmit
   Interrupt is not available the TSCC shall respond C_NACKD (Source = TSI, Target = Interrupting MS)",
   6.4.14.3.4.2), and the call goes on. The called MS resuming by itself after a payload interrupt (6.6.2.6.6) isn't
   built.

Call diversion (6.6.7), on unless `call_diversion` is false (then C_NACKD(Not_Supported) from the C_RAND's target):

1. Set (DIVONOFF 1, table 6.61): C_RAND 1000b to MSI (to an MS) or GPI (to a talkgroup), Divert Kind the services
   (voice, packet data, UDT short data, status), SDATA_VAL 00b. C_AHOY from DIVERTI (Service_Kind 1000b,
   Service_Options_Mirror the C_RAND's, Appended_Blocks 00b, or 01b when the C_RAND's Proxy Flag is 1:
   6.6.7.1.1.1), the upload slots, C_UDTHU (table 6.63: target MSI or GPI, the Address Format,
   A 0, SF 0), then C_ACKD from the C_RAND's target (table 6.60): Message_Accepted, or Transient_Sys_Refused for
   an address that can't be (the MS itself, a gateway, an all-call, a talkgroup outside `tg`, another format).
   PSTNI, PABXI, LINEI, DISPATI and IPI get Transient_Sys_Refused at once: no such gateway here.
2. Clear (DIVONOFF 0, single part): to TSI clears the MS's own diversions of the kinds given; to DIVERTI clears the
   other MSs' diversions to this MS (table 6.64; talkgroup diversions only their MS clears). C_ACKD(Message_Accepted)
   from TSI or DIVERTI.
3. Diverting (6.6.7.2): an individual voice call (not ALS), packet data, UDT short data or status request to a
   diverted MS gets a UDT header instead (C_UDTHD: SF 1, A 0, target the caller, source MSI or GPI by table 6.65,
   the Address Format with the diverted address, One Key flag 0: 7.2.36 gives it to DGNA only), sent twice; the
   request ends there. A UDT poll gets
   C_NACKD(Div_Cause_Fail) (6.6.5.1.1). A caller that is the diverted address gets the call as usual.
4. The site keeps 32 MSs' diversions, one address per kind, in RAM, apart from registration: they last until
   cleared (or a restart), registered or not. Requests from the network to a diverted MS aren't diverted.

Choices where 361-4 leaves them open or contradicts itself (checked against the text on 2026-11-13):

- The final acknowledgement of a stun, revive or kill: the figure text and 6.4.9.1 / 6.4.9.2.1 say
  Message_Accepted (0x60, whose direction bit means "TS to MS"), tables 6.22 / 6.26 say MS_Accepted (0x44). The site
  takes any ACK reason; its simulator sends Message_Accepted without authentication (6.4.9.1.2 has no table) and
  MS_Accepted with it (the tables). 6.4.9.2.0 c) also names Authentication_Response for that answer; taken too.
- The response to the MS's challenge: 361-4 doesn't say how the TSCC computes it. The site uses the registration's
  algorithm (6.4.8, figure 6.30) with the MS's K, and its PSN when one is provisioned (figure 6.30's XOR). With no
  PSN both readings agree.
- An MS's C_ACKVIT with a challenge outside 000000h-FFFCDFh is answered anyway.
- The diversion notice's source is MSI or GPI (table 6.65), though the call procedures say DIVERTI (6.6.2.2.5 and
  others). A status diversion to a talkgroup is kept, though table 6.65 has no talkgroup row for status.
- The diversion upload's header target: MSI or GPI (tables 6.59, 6.63) or DIVERTI (table 6.35): the site takes the
  C_RAND's target and ignores the header's.
- DGNA from an MS: the acknowledgements after the upload (C_WACKD / C_QACKD, the mirrored final C_ACKD, refusals)
  come from the called MS's address (table 7.23: "the request's destination"); before the upload, from DGNAI. The
  text doesn't say which; diversion's final acknowledgement comes from the C_RAND's target (6.6.7.1.1.2).
- A stunned MS's requests get Perm_User_Refused; requests to it MSaway_Refused; ALS is off by default, diversion on.
- The ALS termination: the interrupting MS "shall then return to the payload channel in either case"
  (6.4.14.3.4.1) but "shall remain on the TSCC" (6.4.14.3.4.3). The simulated MS stays on the TSCC; the site doesn't
  care (section 3.20).

### 3.19 The composite TSCC (361-4 5.3.2)

`services.composite_tscc` (off by default) makes the TSCC composite: "A composite TSCC may suspend its control
channel function and revert to a payload mode" when "all other payload channels within a particular TS are busy"
(5.3.0, 5.3.2). It is for a site with few channels: one carrier (TS1 the TSCC, TS2 the only payload channel), such
as a hotspot modem, gets a second call at once.

- When a call finds no payload channel free (a request, the queue, a call from the network, packet data), the
  controller gives it the TSCC's own slot, if the TSCC isn't mid-way through an MBC or a short data transfer. The
  grant (TV_GRANT, PV_GRANT, a data grant) names the TSCC's physical channel and LCN 0. It goes on the TSCC twice,
  ahead of anything queued; then the slot is the call's. Pre-emption (section 3.9) still applies; a free payload
  channel is always used first. A
  payload channel sending its P_CLEAR counts as free: the call queues for it (C_QACKD, a few slots) rather than
  taking the TSCC for a whole call (on air, 2026-11-14, a call asked during TS2's P_CLEAR held the TSCC 6 s). A call
  queued while the TSCC couldn't go (its MBC's second block due) gets the slot as soon as it can, not when a payload
  channel closes.
- A talkgroup call from the BrandMeister login doesn't take the slot unless `services.composite_brandmeister` is on:
  a busy talkgroup's overs back to back held the TSCC for minutes on air, and a radio that sent a registration
  meanwhile went hunting with no Aloha to come back to. It waits for a payload channel as any network call
  (`timers.net_queue_s`). Calls from the MQTT network, calls asked on the air and individual calls from BrandMeister
  (an answer to a radio here) still may. Nor does one join a call on its talkgroup already on the slot (one asked on
  the air): that over is dropped (`busy`). Tests: `brandmeister_group_on_composite_tscc`,
  `brandmeister_group_joins_tscc_slot_call_only_when_allowed` (rust t3tests).
- A phone call never takes the slot (3.23.3): it lasts minutes, and on air a radio that lost one couldn't ask to
  rejoin it, with no TSCC to ask on.
- While the slot carries the call, the TSCC sends nothing: no C_ALOHA, no answers, no broadcasts. Random access,
  registration and short data wait (5.3.2 a), b)). Blocks heard on the slot go to the call (P_MAINT); a C_RAND there
  isn't answered. The CACH on the TSCC's carrier sends P_SYS_Parms with Payload Channel Type 1, "Payload Channel is
  Composite Control Channel" (7.1.2.2, table 7.34; 7.2.34), in place of C_SYS_Parms (7.1.2.1: "never transmitted
  when neither of the timeslots of the physical channel are a TSCC"). The other carriers keep Payload Channel Type
  0. The AT bit for TS1 says whether the call's inbound is in use.
- The call runs and clears as any other: hang time, call timer, P_MAINT DISCON, then P_CLEAR on the slot (channel 0:
  back to the control channel). Then the TSCC returns ("When the payload call is completed, the channel returns to
  its control channel function", 5.3.2 b)) with a C_ALOHA first. What it had queued before or during the call
  (grants for other calls, answers) is dropped as stale; MSs ask again. Two things aren't: a call opened on the
  other slot while this one was lent (the queue served, a call from the network) gets its grant then, twice, as at
  an open (it never aired: an individual or data call has no Late_Entry repeat to carry it); and an availability
  check owed meanwhile (C_AHOY for a call from the network) waits for the TSCC with its tries kept, instead of using
  them up unsent and failing the call with MSaway. Tests: `composite_grant_owed_while_lent`,
  `composite_ahoy_waits_while_lent` (rust t3tests).
- No Late_Entry grants while the slot is lent: they go on the TSCC (6.6.2.4.1), and an idle MS "loses the control
  channel" meanwhile (5.3.2). A member that misses the grant misses the call (but see the next item for RadioFoundry
  radios); a standard MS follows grants, not a
  voice LC heard on its TSCC's slot. So a group grant that will lend the slot waits for the sleeping members' wake
  frame like any other (section 3.11, `power_save_group_hold_s`; C_WACKD to the caller meanwhile), and the grant
  goes out twice. RadioFoundry's MS engine does the same (no joining on the voice LC; RadioFoundry 31f7eaa0).
- Late entry on the lent slot (`services.composite_late_entry`, off by default): while the slot is lent and its
  call hangs (no talker), the Late_Entry grant repeats that fall due (`grant_every_s`, per call) go on the slot as
  P_GRANTs, the TV_GRANT's format with Late_Entry 1: the other slot's call's and its own (6.6.2.5.2: "The TS may
  announce a new call on a payload channel using a P_GRANT"; manufacturer specific). An MS that lost the control
  channel waits on this slot (5.3.2), so it can follow one into a call it missed the start of. MSs in the lent
  call ignore them unless they're idle. P_PROTECT and a presence check go first. Other makers' radios most likely
  ignore a P_GRANT on a payload channel; RadioFoundry's MS engine follows one when idle (on air 2026-11-15).
  Only an MS already camped waits on the slot: one switched on meanwhile camps on a C_ALOHA, so once the TSCC is
  back. The short LC stays Type 1 through the slot's P_CLEARs (`clear_repeats`), so an MS sees one up to ~0.4 s
  after the first P_CLEAR. Test:
  `composite_late_entry_on_the_lent_slot` (rust t3ctltests: an MS switched off through a call's grants and the
  lend joins the call from the lent slot's hang time; without the setting, only once the TSCC is back) and
  `rdofradio_e2e_t3_late` (the same with air MSs: `1000003 off`, then `on` while the slot is lent).
- Covered in the simulator (rust t3ctltests, t3tests): a group call, an individual call, confirmed packet data and
  an emergency call each on the lent slot while TS2 is busy; a sleeping member joining after its wake frame; a call
  from the network opening there; and on the simulated modem (host-tests/e2e_t3_hat.sh, its second run), an
  individual call on TS2 with another on the TSCC's slot, the key held, every burst on its slot.
- The MS simulator: an idle MS whose TSCC's CACH says P_SYS_Parms with Payload Channel Type 1 waits for the TSCC
  rather than hunting, and holds its random access (5.3.2 a): a request made meanwhile goes when the TSCC is back,
  no tries lost); C_SYS_Parms ends that (`rdof_t3ms_slc`, fed by the air paths from `rdof_t3unit_slc`).
- The radio layer: with a TSCC, channel 0 is also a payload channel (`rdof_t3rf_t.composite`), opened only when
  the controller opens it. Each slot the unit sets `rev` from the controller's `rdof_t3_slot_out_t.rev`: 1, channel
  0's outbound comes from its payload path (warm-up, repeat, P_CLEAR) and its inbound goes to it, not to the TSCC;
  2, while the TSCC still sends the grant, the outbound is the TSCC's but the inbound is already the call's. The
  unit sets it for each outbound slot when the radio layer asks for that slot's CACH, so a split half's pump, which
  sends slots ahead, gets it too (before, its composite call's P_CLEAR went out as TSCC blocks). The MS
  that asked sends its voice header as soon as it reads the first grant: on the MMDVM HAT site (2026-11-13) that
  header went to the TSCC and was lost, and the call aired without one.

On air (2026-11-14, the Pluto as one carrier, a RadioFoundry radio): all of the above, both ways. The CACH says
Payload Channel Type 1 for the rest of the short LC cycle after the P_CLEAR (the cycle is 4 slots); the radio sees
one more and the C_ALOHA right after ends its hold.

The cost to throughput, which 5.3.2 says "shall be assessed": `status` has `trunk.composite` (mqtt-net.md 16) with
the lends, the seconds lent in all and the longest lend; each return logs the lend's length and the totals
("composite TSCC: the control channel again after 6.2 s (3 lends, 14.0 s in all)"). While lent, random access,
registration and short data wait, so the seconds lent are the TSCC's time off.

Not built: an air MS that reads the short LC on air (the simulator's air MSs take it from the unit).

### 3.20 Transmit interrupt (361-4 6.4.14, 6.4.15)

`services.transmit_interrupt` (off by default) turns it on. 6.4.14.0: "If a Tier III TS or MS supports this feature,
the feature shall be implemented as described in this clause and in clause 6.4.15": optional, so off by default, and
off a request gets C_NACKD(Not_Supported) from TSI as 6.4.14.3.3.1 and 6.4.14.3.4.2 ask. On, the site serves the
three de-key cases a TS starts besides the emergency pre-emption (3.9, 6.4.14.3.1); the code is
`rust/src/t3intr.rs`.

What 361-4 asks of the TS, and what is built:

| Clause | The TS | Built |
|---|---|---|
| 6.4.14.3.3.1 | Match a payload interrupt (status 125 to a talkgroup, or to an MS ID: "matched with the MS IDs engaged in voice calls on the payload channels") with a call; answer C_ACKD(Message_Accepted) or C_NACKD (Not_Supported, Perm_User_Refused) from TSI to the interrupting MS; de-key the talker | yes |
| 6.4.14.3.4.2 | ALS termination: status 123 from the ALS caller to the called MS; answer from TSI; de-key the called MS; "Following the cessation of inbound PDUs, the payload channel shall send additional P_Clear PDUs" | yes |
| 6.4.14.3.2 | Call timer expiration: "If a party is transmitting the TS shall use the Reverse Channel Signalling ... 0100b"; then P_Clear | yes, under the same setting |
| 6.4.15.1 | The de-key: RC 0100b (command) or 0101b (request, the MS decides); "If the MS continues to transmit the TS shall continue to service the ongoing voice call"; may send P_PROTECT(EN_PTT_ONE_MS) to the interrupter, limited in number | 0100b; the call goes on; P_PROTECT, at most 17 |
| 6.4.14.3.3, 6.4.14.3.4 | The same, started by a gateway (a line connected party, a dispatcher) | no: no gateways (1.2) |
| 6.4.14.2 | Power control in a de-key | no: the site sends no power control |

The payload interrupt (6.4.14.3.3):

1. A listening MS leaves the payload channel and sends a status call with status 125 (the Status Transport Service,
   3.10), G/I 1 to the talkgroup, G/I 0 to an MS: either party of an individual call, or the talker of a group call.
2. The TSCC finds the voice call: the talkgroup's (a group call, an all-call or a broadcast call), or an individual
   call the target is a party of (a duplex or data call isn't one), or a group call the target talks in. It answers
   from TSI:
   - no such call, a call being cleared or de-keyed for something else, a network talker while the network link is
     down, or the interrupter itself talking: C_NACKD(Not_Supported);
   - an all-call or a broadcast call (one way: its parties don't transmit, 6.6.2), an individual call it isn't a
     party of, a talkgroup outside `tg`, or another MS's interrupt of the call under way: C_NACKD(Perm_User_Refused);
   - else C_ACKD(Message_Accepted). A repeat request is answered again.
3. The MS goes back to the payload channel whatever the answer (6.4.14.3.3).
4. A talker on RF gets the RC cease command (0100b, table 6.32) on the other slot of its carrier every 360 ms, as
   in 3.9 (the TSCC's block gives way when that slot is the TSCC). The MS finishes its superframe, sends a
   terminator and stops (6.4.15.2).
5. Once it stops (or with nobody talking: an interrupt in hang time), the channel sends
   P_PROTECT(EN_PTT_ONE_MS) (table 7.31: Protect_Kind 011b, G/I 0, target the interrupter, source TSI) in place of
   every other hang burst of its slot, for up to 2 s (at most 17 PDUs; the hang lasts at least that long). The
   addressed MS "shall enable the PTT"; the others "shall disable the PTT" (6.6.2.3.1.3). It stops when anyone
   talks; the interrupter's talk is the call's next talk, under the call's own timer.
6. A talker that doesn't stop within 3 s keeps the call; the interrupt ends there.

A talker at another site (the call's voice comes from the network): the site accepts as above, sends no RC, and
asks the talker's site with an `sdata` interrupt message (5.9) to the talker. That site finds the talker in a call
with that destination on one of its channels, talking on RF, and de-keys it as in step 4 (the setting on there too),
then sends P_PROTECT to the interrupter on its channel as in step 5, so its own MSs keep off; it answers
Message_Accepted, or Not_Supported (the setting off, the talker not talking in that call) or Perm_User_Refused
(being cleared, or another interrupt under way). Here, once the stream ends the channel sends P_PROTECT to the
interrupter (step 5), and the interrupter's talk goes to the other site as any talk. A refusal, or a stream that
goes on for 4.5 s (3 s plus the network's trips), ends the interrupt: the call goes on. With the link down a network
talker can't be reached: Not_Supported. Not a duplex call's (one isn't across sites).
ALS termination (6.4.14.3.4): status 123 to the called MS of an ALS call (3.18), from its caller. A group G/I or no
such call: Not_Supported; another MS: Perm_User_Refused. Accepted, the called MS is de-keyed as above, then the call is
cleared (P_CLEAR, close reason 7, `CLOSE_INTR`); one that doesn't stop within 3 s is cleared anyway. Not transmitting
at the time: cleared at once. The called MS at another site (an ALS call across sites, 3.18): the caller's site
accepts as above and sends the `sdata` interrupt message with status 123 to the called MS, talking or not. That site
finds its ALS call from that caller and ends it the same way (de-key then P_CLEAR, or P_CLEAR at once), and answers
Message_Accepted, or Not_Supported (the setting off there, no such call, being cleared). The caller's site clears its
channel once the stream stops, or on a refusal (the caller has left; the other site's call then runs until its MS
ends it). It carries none of the rest of that stream: an MS that keeps talking, or re-keys into the same stream
after a break, opens no new call to the caller (the site keeps the last four such streams).

Call timer (6.4.14.3.2): with the setting on, a call whose timer runs out while an MS talks on RF gets the RC cease
first and P_CLEAR once the inbound stops (after 3 s P_CLEAR regardless, the channel held until the inbound stops); off, P_CLEAR at once as before. A network talker, a duplex
call or a call being pre-empted is cleared at once.

Each step is an `EV_ACTIVITY` event of kind `ACT_INTR` (8; op 1 accepted, 2 the talker ceased, 3 it didn't, 4 the
interrupter talks; src the interrupter, dst the call's destination, ref the talker) and a log line, and an mqtt-net
`activity` event `interrupt` (mqtt-net.md §7).

The simulated MS (`RDOF_T3MS_DO_INTERRUPT`, `Ms::interrupt`, `Ms::als_end`; rdofradio scripts `interrupt`,
`ginterrupt`, `als`, `alsend`): listening on a payload channel when the action is due, it goes to the TSCC, makes the status
call, takes the answer only from TSI, and goes back to the channel; accepted, it waits up to 6 s for
P_PROTECT(EN_PTT_ONE_MS) to it and then talks to the talkgroup or the other party (no P_MAINT DISCON after: it isn't
its call). It counts P_PROTECTs to other MSs (its PTT is disabled meanwhile; it doesn't key there anyway). An ALS
caller stays on the TSCC.

Choices where 361-4 leaves them open:

- The cease command (0100b), not the request (0101b): the interrupter asked for the channel and the TSCC accepted.
- P_PROTECT from TSI (table 7.31 doesn't say), only after the talker stopped (the text allows it alongside the RC),
  and every other burst for 2 s ("limit the number"). The capture of a commercial site at hand has no
  EN_PTT_ONE_MS, only ILLEGALLY_PARKED.
- A call that can't be matched gets Not_Supported, a call the MS may not interrupt Perm_User_Refused (6.4.14.3.3.2
  names both without saying when).
- Any party may interrupt; nothing is reserved to a priority. An emergency call may be interrupted: the talker's
  own radio decides by obeying the RC.
- A network talker is de-keyed by its own site, which the interrupter's site asks over mqtt-net: the site that
  sends the RC must be the one the talker hears. The interrupter's site answers C_ACKD at once, as for a local
  talker, rather than holding the MS for the other site's answer: a de-key isn't sure either way (6.4.15.1).
- The call timer de-key goes with the same setting: it is in 6.4.14 and needs the RC as the rest.
- The ALS termination's MS "shall then return to the payload channel" (6.4.14.3.4.1) but "shall remain on the TSCC"
  (6.4.14.3.4.3): the site doesn't depend on it.

Not built: the gateway-started forms, power control in a de-key (6.4.14.2), the ALS
called MS resuming after an interrupt (6.6.2.6.6). Not run on a radio.

### 3.21 Supplementary user data on every call (361-4 6.4.13)

A voice call's C_RAND may carry up to 4 UDTs of user data for the called party, sent before the grant (6.4.13.0):
SUPED_SV 1 (Service_Options bit 4, table 6.40) and SUPED_VAL, the UDTs less one, in bits 3-2 of the 4 dependent
bits. The site (t3sdata.rs `SD_SUPP`):

1. Individual call: after the availability check's answer (OACSU's C_ACKU, or FOACSU's Call Answer), so the data
   goes only to an MS that took the call (6.4.13.1). Talkgroup call: at once, with C_WACKD to the caller.
2. Inbound: C_AHOY from SUPLI to the caller (table 6.29): Service_Options_Mirror 0, G/I 0, Appended_Blocks the
   UDTs less one, Service_Kind the request's (0000b or 0001b). The caller uploads C_UDTHU to SUPLI with SF 1 (table
   6.30); a C_NACKU ends this part. A caller that asks again while the C_AHOY is out gets it again.
3. Outbound: C_UDTHD from SUPLI to the called MS or talkgroup, SF 1, the blocks as they came (table 6.31). An MS
   answers C_ACKU (Message_Accepted) to SUPLI, the download repeated `sd_tries` times until it does; a talkgroup's
   goes `sd_repeats` times with no answer.
4. Then the grant (or the queue), whatever happened: 6.4.13.0 leaves the TSCC the choice of going on without the
   data (a) or C_NACKD (b); the site goes on. No room for the transfer, or 3 TNP times without an end, also go on.
   The log says "supplementary data from A to B: delivered", "not uploaded" or "not taken".

The simulated MS (`Ms::set_supp`, `set_supp_as` for a character format) sends SUPED_SV on its voice calls, uploads
on the C_AHOY from SUPLI, and takes a download from SUPLI (answering an individual one), held for the call
(`Ms::supp`, a character format less its pad; the site's repeats of one download counted once). On air (2026-11-14)
both ways with a commercial portable running RadioFoundry's MS engine: an air MS's data to it on an individual call,
and its ISO 8-bit data to a talkgroup and to an air MS.

Across sites, the caller's site sends the data once uploaded (5.9, what 7). For an individual call that's after the
called MS's site accepted the setup. That site holds its grant (P_SUPP) until it has downloaded the data from SUPLI,
the call's stream arrives (the caller's site went on without it), or 3 Tnp pass; its result goes back and the
caller's site then grants. A cancel in the meantime goes on as a setup cancel. A `wide_tg` talkgroup's data goes to
every site, which downloads it to its members (repeated, no result); the caller's site grants after its own repeats,
so a far site's last repeats may overlap its grant.

A packet data call's C_RAND carries it the same way (table 6.50: SUPED_SV, SUPED_VAL in dependent bits 3-2; t3pdata.rs
`PD_SUPP`): after the availability check for an MS here, at once for a talkgroup, after the far site's accept for
an MS at another site (whose site downloads it while it holds the call for its data). The C_AHOY from SUPLI has
Service_Kind 0010b or 0011b. Then the grant (or the queue), whatever happened. To the site itself (TSI, its data
ID, IPI) there's nobody to give it to: the log says "not taken" and the call goes on (6.4.13.0 a). The simulated MS
sends SUPED_SV on its data calls too, except to IPI.

UDT short data (table 6.55: SUPED_SV, SUPED_VAL in bits 3-2 beside SDATA_VAL in 1-0; t3sdata.rs `S_AFTER`): the
C_AHOY from SUPLI (Service_Kind 0100b or 0101b) comes before SDMI's (6.6.4.1.2, 6.6.4.5: the MS's order), and the
supplementary data goes down first (6.6.4.1.3 b); the short data's upload waits for it, 4 Tnp at most. Sim-tested
here; across sites the parts go as for voice and short data, not tested together.

A status (table 6.57: SUPED_SV is Service_Options bit 5, above the status's five MSBs; SUPED_VAL in dependent bits
3-2): as for short data, the C_AHOY from SUPLI (Service_Kind 0111b) and the upload first, the download to the
called MS or talkgroup, then the status's C_AHOY (6.6.6.1.2.1.2 e; 6.4.13 leaves the order to the call). 4 Tnp at most
for the supplementary data; no room, the status goes on without it. Sim-tested.

### 3.22 Field-site behaviors on a payload channel

Off by default; for a radio to meet on the bench what it met at a site (`rust/src/t3park.rs`). Each is a
`services` setting:

- `payload_late_entry`: the call's grant with Late_Entry 1 (the TV_GRANT format, a P_GRANT on the payload channel,
  6.6.2.5.2) on the payload slot itself, every `timers.grant_every_s` in the call's gaps (its hang time and the wait
  before the first voice). Group and all-calls; not an individual or a data call.
- `illegally_parked_s` (0-60 s): a voice call opened from RF waits for its caller's voice with
  P_PROTECT(ILLEGALLY_PARKED) (Protect_Kind 010b, table 7.82; Group the call's, target its called party, source the
  caller) in every other slot of the channel, for this long. The hang time doesn't end the wait. When someone
  talks, the wait ends. When the time is up with no voice, C_ACKD(Message_Accepted) to the caller, source the called
  party, then the clear.
- `clear_lpcn` (0-4095): P_CLEAR names this channel (in place of 0).
- `ack_before_grant` (bool), `ack_before_grant_gap_s` (0-2 s, 0.12): a group or all-call from RF gets
  C_ACKD(Message_Accepted) on the TSCC first (target the caller, source the talkgroup), then its grant the gap or
  more after the C_ACKD went out. The simulated MS (t3ms.rs) takes that final C_ACKD as its request's answer
  (Message_Accepted is a final reason, 7.2.8) and doesn't follow the grant.

The TSCC's carrier's C_BCAST Chan_Freq (`broadcast.chan_freq_s`) already names every carrier, the TSCC's included.
Host tests `t3ctltests::parked_call_protects_then_acks_and_clears`, `t3ctltests::ack_before_grant`.

### 3.23 Phone calls (telephone interconnect, 361-4 6.6.2.1, 6.6.1.4.1.2)

Voice calls between an MS and the PSTN gateway (PSTNI, table A.8). rdofradio bridges them to a telephone line: a
SIP account (RFC 3261) and a network vocoder for the AMBE+2 voice. Off unless the app has `phone` (3.23.6); off,
a C_RAND to PSTNI gets C_NACKD(Not_Supported) as before. Up to `max_calls` calls at once (1 by default, at most 4),
each on its own payload channel, RTP port and vocoder session; past them a dial gets C_NACKD(SYSbusy) before its
digits, and an INVITE 486 (test: `two_calls_on_the_line`, rust t3phtests; `two_calls_at_once`, rust sip;
`e2e_t3_phone2.sh`). One SIP account carries them all; a one-carrier site has one payload channel, so 1 fits it.
Half duplex today; full duplex is designed for (3.23.8). Code: `rust/src/t3phone.rs` (the controller's part),
`rust/src/t3phline.rs` (the line), `rust/src/sip.rs`, `rust/src/g711.rs`, `rust/src/vocoder.rs`.

#### 3.23.1 An MS calls a phone

6.6.2.1.2, figures 6.44, 6.47-6.50:

1. The MS sends C_RAND, Service_Kind 0000b (individual voice), target PSTNI, any service options. Proxy Flag 0
   says 1-20 digits follow (one UDT block), 1 says 21-44 (two blocks), table 6.40.
2. The site checks the request as an individual call (registration, `private`, a stunned MS), then the line: down
   gets C_NACKD(Transient_Sys_Refused, 0x23), a call already on it C_NACKD(SYSbusy, 0x27), the MS in a call
   C_NACKD(Called_Party_Busy, 0x2E).
3. C_AHOY from PSTNI, Service_Kind 0000b, Appended_Blocks 1 or 2 (table 6.41): the site asks for the digits. The
   MS uploads C_UDTHU (UDT_Format BCD, 0010b; target PSTNI; SF 1; table 6.35). BCD per B.3.3 and table 7.46: 0-9,
   `*` = 10, `#` = 11, the first digit in the high nibble, the rest DigitNULL (15); Pad_Nibble counts the unused
   nibbles. A damaged or missing upload gets C_NACKD(UDT_CRC, 0x30) (3.15's upload rules).
4. The site sends C_WACKD and dials: an INVITE to `sip:DIGITS@domain`, the MS's ID as the From's display name and
   in a P-Asserted-Identity (RFC 3325), so a server that trusts the site shows the MS as the caller (test:
   `a_call_names_its_caller`, rust sip). It repeats C_WACKD while the line works.
5. The far end rings (180 or 183): C_ACKD(MS_Alerting, 0x46) from PSTNI, local ringing (figure 6.49).
6. The far end answers (200): a PV_GRANT on a payload channel, target PSTNI, source the MS (table 7.9), twice,
   as an individual call's grant (6.6.2.1.5).
7. The far end refuses, or doesn't answer within `ring_s`: C_NACKD from PSTNI. 486 or 600 gives
   Called_Party_Busy (0x2E), 404, 410, 484 or 604 NoReg_MSaway (0x24), 408, 480 or 487 MSaway (0x25), 415, 488 or
   501 Not_Supported (0x20), other 5xx SYSbusy (0x27), the rest Recipient_Refused (0x14).
8. The MS cancels (Service_Kind 1111b, 6.6.1.2.1) before the answer: C_ACKD to it, CANCEL to the line.

A repeated C_RAND while this goes on gets the answer it would have had (the upload asked again, C_WACKD, or
C_ACKD(MS_Alerting)). An MS already on the call's channel gets its grant again.

#### 3.23.2 A phone calls an MS

6.6.1.4.1.2. An INVITE comes in from the SIP server:

1. The MS it's for: the To header's user part, then the request-URI's, the first that is an MS ID (1-16776415)
   and isn't the account's own user; else `phone.ms`; else none.
2. An MS named: the caller's number (the From user part), when it's digits, * and #, goes to the MS first as a UDT
   download from PSTNI (table 6.33: BCD, Supplementary_Flag 1, no answer asked), so the MS can show who calls;
   a name or "anonymous" sends none (test: `line_call_sends_the_callers_number`, rust t3phtests). Then the site
   runs the availability check from PSTNI (C_AHOY, OACSU or FOACSU as `foacsu` says) and
   answers 180 to the line. The MS accepts: a PV_GRANT, target the MS, source PSTNI, and 200 to the line. An MS
   not registered, busy or refusing: the INVITE refused (480, 486 or 603); no free channel: 503. Busy is an MS in an
   individual call, or the caller of any call still live (talking or in its hang): it's on that payload channel and
   wouldn't hear the C_AHOY (on air, a radio in its group call's hang missed the checks and the call failed MSaway).
3. No MS named: the line answers at once (200) and the caller dials the MS's ID with RFC 4733 events (in-band
   tones aren't decoded), then `#`, or stops for 4 s. The call then goes as in 2. No ID within 20 s, or not an
   MS ID (more than 8 digits included: never the MS its first 8 name): BYE.
4. The line hangs up (CANCEL) before the MS answers: the call is withdrawn (with FOACSU, a C_AHOY with
   Service_Kind 1111b to the MS that had answered, 6.6.1.2.2).
5. The MS's answer acknowledges PSTNI (C_ACKU target PSTNI), as a refused dial upload does: only an MS's dial
   upload is ended by one, never its other short data waiting for its upload. Test: `pstni_acks_end_the_dial_alone`
   (rust t3sdata).

#### 3.23.3 On the payload channel

The call is an individual voice call on one payload channel, in aligned timing:

- The MS's voice goes to the line. Each voice burst's three frames are decoded by the vocoder to 160 samples each
  (20 ms, 8 kHz) and sent by RTP: G.711 (PCMU or PCMA as the far end chose), 20 ms a packet, after a 60 ms
  start buffer; silence fills the gaps.
- The line's voice goes to the MS. RTP's G.711 is decoded, coded by the vocoder, and sent on the channel's
  outbound as a voice call from PSTNI to the MS: one voice LC header, then superframes with the embedded LC from
  answer to clear, and the terminator at the end. A quiet line goes out as its quiet audio; when RTP stops, the
  radio layer fills silence. The outbound never drops, so the MS stays on the channel through the far end's pauses
  (TV_Inactive) and an MS that returns late enters from the embedded LC. The line's bursts carry no network
  position: each takes the next place on the air, so a slow line (its clock behind, the vocoder late) plays late
  but never loses a burst or starts the stream over, which would break the superframe (a header and a gap every few
  seconds made an MS lose sync and leave the call).
- A line ahead of the air (its clock fast, frames that come at once) comes back to the prebuffer: the depth a whole
  3 s window stayed over it (measured across its talkspurts) is dropped a burst at a time (a silent one at once, a
  speech one at most a second apart; none once the queue has run dry), and past 16 voice bursts queued (960 ms)
  one is, never two in a row until the queue nears full. Each one's place goes to the next, so the superframe stays
  whole and the queue never fills. A talkspurt that starts while the last one's tail still plays waits for it, and
  the tail plays out without a gap.
- With `vox` on, the line keys the outbound only while its level is over `vox_dbfs`, with 800 ms of hang: a voice
  call per talkspurt, the call hang time's terminators between them (361-1 5.2.1.4).
- The channel is a gateway's call in the radio layer (`rdof_t3rf_gw`): the MS's inbound goes up to the line and
  isn't repeated, and the MS's voice doesn't take the outbound (RF doesn't beat the network here, 9.2). The MS
  hears the line between its own transmissions; the line hears the MS whenever it transmits.
- No hang time ends a phone call: it ends on the MS's P_MAINT DISCON, the line's BYE, the call timer
  (`call_s`, T_MS-LINE_TIMER), or the site's own clear.
- Its outbound is the line's voice from answer to clear, so the controller puts nothing between its bursts: no
  Late_Entry grant (`composite_late_entry`, `payload_late_entry`), presence check, P_PROTECT or illegally parked
  clear. A data burst inside a voice superframe ends the call for an MS (on air, a P_GRANT for the other slot's
  call every 1.2 s ended a phone call a second after it was answered).
- It takes a payload channel, never the composite TSCC's slot (3.19). With none idle, a network call on one
  (BrandMeister or MQTT, nobody talking on the air) is cleared for it (RF beats the network, 9.2) and the call
  queues for that channel; a local call isn't, and the phone call waits in the queue (`timers.queue_s`) for a
  channel, which a network call then doesn't get, but for an emergency call, which goes first. Tests:
  `phone_call_beside_a_busy_payload_slot`, `an_emergency_from_the_network_goes_before_a_waiting_phone_call` (rust
  t3phtests).
- The line checks each call's channel against the controller's (`rdof_t3_phone_on`) every tick: one the controller
  no longer gives the call (its end lost with the event queue full) ends at the line too, so neither side's voice
  goes on the next call there.
- An MS that lost its call asks again on the TSCC (C_RAND to PSTNI): the PV_GRANT sends it back to the call's
  channel. Test: `ms_back_on_the_tscc_rejoins_its_call` (rust t3phtests).
- C_BCAST CallTimer_Parms (table 7.70) carries T_MS-LINE_TIMER (table A.5), `phone` on or off.

#### 3.23.4 Ends

- The MS ends the call (P_MAINT DISCON) or the call timer runs out: P_CLEAR on the channel, BYE to the line.
- The line ends it (BYE): P_CLEAR.
- The line's vocoder stops answering, or its registration is lost: the line is down for new calls (2 in 3.23.1);
  a call on the air goes on until either end clears it.
- The network (MQTT or BrandMeister) going down ends what waits on it, but a phone call's other party is PSTNI, on
  the line: a call ringing or being set up goes on. Test: `the_network_going_down_leaves_a_phone_call` (rust
  t3phtests).
- The web page's activity shows each step (`phone` entries in `/api/trunk`: dial, alerting, connect, failed, end,
  cancel). In last heard, PSTNI shows as "Phone".

#### 3.23.5 The line: SIP and RTP

A minimal SIP user agent (RFC 3261, UDP only):

- REGISTER to `sip.server` asking for `register_s`, renewed at half the time the server grants (its Expires);
  digest authentication (RFC 2617, RFC 3261 22: MD5, qop `auth` or none) on 401 and 407, twice at most. A
  refused registration (a 403, say: the password, or the account's allowed addresses) is logged with its code and
  tried again a minute later, the wait doubling with each refusal in a row to 32 minutes, so a wrong password doesn't
  get the site's address banned by a PBX that bans repeated failures. Test: `refused_registration_backs_off` (rust
  sip).
- Behind NAT: the server's responses to REGISTER say where it saw the site (Via `received=`, `rport=`, RFC 3581).
  When that isn't the site's own address, the Contact and the SDP carry it (the RTP port as `rtp_port`, taken as
  kept by the NAT), so a server that sends RTP where the SDP says (no symmetric RTP: a PBX with its NAT handling
  off) reaches the site; on air, the line's audio never came back until it did. Test: `learns_its_public_address`
  (rust sip).
- INVITE, ACK, CANCEL and BYE both ways; OPTIONS answered 200. A second INVITE during a call gets 486. A
  re-INVITE in an established call (a session refresh, hold, the far end's audio moved) gets 200 with the call's SDP
  as it stands, sent until its ACK; a new address for the far end's audio is taken (0.0.0.0, on hold: no audio
  either way). One while the call is still being set up gets 491. Test: `takes_a_call` (rust sip).
- Digest: of several challenges (a server offering SHA-256 lists it first, RFC 8760), the MD5 one is answered.
  Test: `registers_with_digest` (rust sip).
- An INVITE's Record-Routes go back in its responses (RFC 3261 12.1.1), so a record-routing proxy's ACK and BYE
  reach the site through it. Dialog headers (To, From, Contact) up to 255 bytes are kept whole; a call with a longer
  one is refused (500), never kept with its tag cut off. Test: `long_dialog_headers` (rust sip).
- Requests are retransmitted from 500 ms, doubling (non-INVITE to 4 s), and given up after 32 s. A provisional
  response to REGISTER (a proxy's 100) slows its retransmissions to 4 s; it never sets off a new REGISTER, and a
  final response to an earlier one is dropped. Test: `registers_with_digest` (rust sip).
- A refusal of a call from the line (486, 487 after a CANCEL, 488, 503, ...) is sent again from 500 ms, doubling to
  4 s, until its ACK or 32 s, and to the INVITE again meanwhile, so one lost isn't taken as a new call. Test:
  `refusals_go_until_their_ack` (rust sip).
- Every request goes to `sip.server`: no DNS SRV, no Route sets, no TLS. NAT: `rport` in the Via; the SDP and
  Contact carry the host's own address. A site behind NAT needs the server to fix up media (most do) or a public
  address.
- The UA talks to its server alone: a message from any other address is dropped unanswered (a scanner's INVITE
  would ring the site's radios, a forged BYE end a call), and logged at the first and each hundredth. RTP is taken
  from the SDP's address or the server's (one relaying the media), and the vocoder's answers from its address
  alone (another host's would go on the air). Tests: `talks_to_its_server_alone` (rust sip), `test_phone_line`
  (test_t3unit).
- The server and the vocoder are looked up on a thread of their own (a lookup can take seconds): the line starts
  once both resolve, tried every 30 s until they do (a host that boots before its network is up), and looked up
  again every 15 minutes; on a new address the line starts again on it once no call is in hand (dynamic DNS). A
  line started again, or stopped, is down at the controller until it registers, so a dial is refused up front.
- The line's UDP ports are bound without sharing: one another program holds (a PBX on the same host) fails, said,
  and phone calls are refused, rather than the two splitting its datagrams.
- An INVITE taken keeps only the headers its responses copy (Vias, Record-Routes, From, Call-ID, CSeq), so one
  longer than a message the site sends (headers of its own, a long SDP) is answered. Test: `takes_a_long_invite`
  (rust sip).
- The dialed digits go in the Request-URI and the To as the URI's user part, `#` escaped (`%23`, RFC 3261 25.1),
  so a feature code such as `*98#` reaches the server. Test: `places_a_call` (rust sip).
- A canceled call whose INVITE's 487 never comes (lost) is given up after 32 s (timer B), so it can't hold its slot
  for good. Test: `busy_and_cancel` (rust sip).
- SDP (RFC 4566) offers and answers PCMU (0) and PCMA (8), `codec` first, and telephone-event (101). RTP (RFC 3550)
  from `rtp_port`, RTCP from the next port: a sender report every 5 s and a BYE at the end. RFC 4733 events in
  (DTMF for 3.23.2); none out.

#### 3.23.6 Settings

Under the `tier3` app:

```json
"phone": {
  "sip": {"server": "sip.example.com", "user": "5550100", "password": "example", "rtp_port": 40000},
  "vocoder": "vocoder.example.com:2460",
  "ms": 0, "call_s": 600, "ring_s": 45, "max_calls": 1
}
```

| Key | Type | Default | Meaning |
|---|---|---|---|
| `enabled` | bool | true | off: the settings kept, phone calls refused as with no `phone` |
| `sip.server` | host | required | the SIP server (registrar and proxy) |
| `sip.port` | port | 5060 | its port |
| `sip.domain` | text | `sip.server` | the domain in the account's and called URIs |
| `sip.user` | text | required | the account's user |
| `sip.auth_user`, `sip.password` | text | `sip.user`, `""` | its digest credentials |
| `sip.local_port` | port | 5060 | the site's SIP port |
| `sip.rtp_port` | port, even | 40000 | the first call's RTP port, RTCP the next; each call after it two more |
| `sip.register_s` | 60-86400 | 300 | the registration's time |
| `sip.codec` | `pcmu`, `pcma` | `pcmu` | the G.711 law offered first |
| `vocoder` | `host` or `host:port` | required | the network vocoder (3.23.7), port 2460 unless given |
| `ms` | 0-16776415 | 0 | the MS a call from the line that names none goes to; 0: the caller dials one (3.23.2) |
| `call_s` | 0-4094 | 600 | the call timer (T_MS-LINE_TIMER, 6.6.2.3.1.0 b); 0: infinity |
| `ring_s` | 5-120 | 45 | how long the site waits for the far end to answer |
| `vox` | true, false | false | the line keys the outbound only while it talks (3.23.3); false: the outbound runs for the whole call |
| `vox_dbfs` | -90 to -10 | -50 | with `vox`: the line's level that keys the outbound |
| `max_calls` | 1-4 | 1 | calls at once: each takes a payload channel, two RTP ports and a vocoder session |

`enabled`, `call_s` and `ring_s` are the controller's (`rdof_t3cfg_apply`, the manager's `cfg` may carry them);
the rest are the line's (`rdof_t3cfg_phone`), local only. The password is in the settings file in clear, as
the other networks' are.

#### 3.23.7 The network vocoder

The site has no AMBE+2 coder. It uses a network vocoder server that speaks DVSI's AMBE-3000 packet protocol over
UDP (the AMBE-3000R manual's packet format, section 6): one packet a datagram, to `vocoder` (port 2460 by
default), from an ephemeral port: one port, so one server session, for each of the `max_calls` calls. Answers
come back to that port, in the order asked. The client is behind a small
interface (`vocoder::Vocoder`: frames in, PCM out and back), so another transport can be added beside it.

Packets: START 0x61, LENGTH (2 bytes, big-endian: the bytes after TYPE, the parity field included), TYPE (0x00
control, 0x01 channel, 0x02 speech), the fields, then the parity field: 0x2F and the XOR of every byte from
LENGTH's first to the 0x2F. The client always sends the parity field; it takes answers with or without one (a
wrong one is an error).

What the client sends:

| When | Packet (hex) | Answer it wants |
|---|---|---|
| Down: every 2 s; up and idle: every 10 s | `61 00 03 00 30 2F 1C`: PRODID | control: `30`, the product ID, `00` |
| After a PRODID answer while down; at each call's start | `61 00 06 00 09 21 0B 03 2F 09`: RATET 33, INIT 3 (encoder and decoder) | control: `09 00 0B 00` |
| Each 20 ms of the line's audio | `61 01 44 02 00 A0` + 320 bytes + `2F` + parity: SPCHD, 160 samples | channel: `01 48` + 9 bytes |
| Each frame from the air | `61 00 0D 01 01 48` + 9 bytes + `2F` + parity: CHAND, 72 bits | speech: `00 A0` + 320 bytes |

- Speech: 160 samples, 8000 a second, signed 16-bit big-endian, in SPCHD (field 0x00, its count 0xA0).
- Channel: rate index 33 (3600 bps: 2450 voice, 1150 FEC, DMR's AMBE+2). CHAND (field 0x01) with its bit count
  0x48 and the 9 bytes of one 72-bit air frame, passed straight through: the frame as the voice burst carries it,
  FEC, interleave and scrambling in place (the burst's bits 0-107 and 156-263 joined; frame f is bits 72f to
  72f+71, the first in byte 0's high bit).
- A control answer's fields each carry a status byte (READY, 0x39, has none); any status other than 0 puts the
  client down. A request not answered within 3 s gets a probe (PRODID): an answer lost on UDP leaves one owed for
  good, and a vocoder still there answers the probe and stays up; one that doesn't is down, probed again every 2 s.
- The line counts the frames it sent to be coded, in order, and pairs each answer with the oldest. One not answered
  in a second is taken as lost, so the answers after it go with their own frames and the count never fills. Test:
  `rdofradio_e2e_t3_phone_lossy` (a third of the answers lost).
- RATET and INIT go again at each call's start: a server may have forgotten a client gone quiet.
- The client sends no PKT_CHANNEL0 field and no SAMPLES field. A server that wants them should take the one-byte
  forms: PKT_CHANNEL0 (0x40) with no value byte, per the manual's table 32, though its prose and tables 97 and 105
  show a 0x00 after it; SAMPLES is field 0x03 (table 108), not 0x30. The manual's example 6.11.2 has the wrong
  LENGTH: it should be 0x0149.

Up means the PRODID answered and RATET and INIT were taken. The line is ready when it's registered and the first
call's vocoder session is up; it then tells the controller how many calls it carries (`rdof_t3_phone_ready`, 0
while it's down), and the controller refuses a dial once that many are set up or on a channel.

#### 3.23.8 Full duplex (the next step, not built)

361-4 offers full duplex to line gateways in offset timing (4.2: "full duplex Line Connected calls in a single
slot"; 6.6.1.6.1; 6.6.2.1 c: "the corresponding full duplex gateways"). What it needs:

- **PDUs.** The MS asks with C_RAND to PSTNDI (0xFFFED0) in place of PSTNI: Service_Kind 0000b (6.6.2.1 c; the
  site should take 1010b too, which a radio may send); the C_AHOY and the digits' upload go to and from PSTNDI. A
  call from the line: C_AHOY from PSTNDI. The grant is PV_GRANT_DX (table 7.10) to the MS, source PSTNDI, with
  its LCN; never a PV_GRANT.
- **Channel and slots.** Offset timing is a carrier's (361-1 5.1.1.2): the MS sends in inbound slot n and hears
  the other outbound slot. A line call takes one inbound and one outbound slot, so an offset carrier carries two
  duplex line calls, or one MS-to-MS duplex call (3.13). The TSCC's carrier stays aligned. The controller marks the
  carrier offset while a duplex call holds it, as 3.13 does.
- **The site.** A duplex phone pend and channel (`F_DUPLEX` with `phone`); the line's voice goes out as it does
  now (3.23.3); the MS's goes in continuously.
- **The radio layer.** `rdof_t3rf_duplex` on the carrier (it exists for 3.13): the MS's inbound read from the
  other slot. The gateway's call (`rdof_t3rf_gw`) already keeps the outbound the line's.
- **The line.** Nothing new: both audio paths and the vocoder's encoder and decoder already run at once. Two duplex
  calls at once need two vocoder channels (a second channel per call, or a server's PKT_CHANNEL field) and two
  SIP dialogs.
- **Echo.** The far end's line echo comes back to the MS while it talks; the SIP provider's echo cancelling has to
  handle it.
- **A one-carrier site (a HAT site, tier3-hat.md).** Its only carrier holds the TSCC in aligned timing, so it
  has no offset carrier: duplex line calls need a second carrier. It answers PSTNDI with C_NACKD(Not_Supported),
  and the MS may call PSTNI half duplex.
- **Settings.** `services.duplex` (3.13) also covers PSTNDI.
- **Tests.** The controller's scenarios (a duplex dial and a duplex call from the line, both talking at once, a
  one-carrier refusal), and the e2e with the peer talking while the MS talks.

#### 3.23.9 Tests

- `rust/src/t3phtests.rs`: an MS dials (the exact form a radio sends: C_RAND Service_Kind 0 to PSTNI, 7 and 25
  digits), the line answers and the MS hangs up, the line hangs up, calls from the line (OACSU, FOACSU, refusals),
  busy both ways, the line refusing or ringing out, no line and cancel, the call timer.
- `sip.rs`, `g711.rs`, `vocoder.rs`, `t3phline.rs` unit tests: SIP parsing and digest (RFC 2617's example),
  registration, calls both ways, CANCEL, retransmissions; G.711 both laws; the vocoder's packets against the
  manual's byte forms and a fake vocoder; voice bursts and dial strings.
- `rdof_site_tests`: the settings, good and refused.
- `rdofradio_e2e_t3_phone` (`host-tests/e2e_t3_phone.sh`, `t3phone_peer.py`): rdofradio with two air MSs; a SIP
  server, a far phone and a fake vocoder on this host. The site registers (digest), MS 1000001 dials 5550123
  (challenged, ringing, answered, voice both ways, BYE), the line calls MS 1000002 by number, then the site's own
  number and dials 1000001 by RFC 4733 events.
- `rdofradio_e2e_t3_phone_ctl` (`host-tests/e2e_t3_phone_ctl.sh`): the peer's `--control` line. The line calls MS
  1000002 with a caller's number, plays the site's audio back (echo) and hangs up; a call is cancelled while it
  rings (487); the status names the number an MS dialed.

A HIL test with no SIP server uses the same peer as the site's line: `t3phone_peer.py BASE SITE_SIP_PORT 0 0 0 --host
<this host> --site <the site> --control PORT`, the site's `phone` block naming this host (SIP at BASE, user
`site1`, password `secret`, the fake vocoder at BASE+3, or a real one). The test calls it over UDP (the file's
header): a call to an MS, cancel, bye, echo and status. The fake vocoder's speech is one fixed frame: the path
both ways, not the sound.

### 3.24 The site's parrot

A `parrot` app beside the site (config-v3.md 6, one ID in `pc`; a `tg` or a range is refused) is answered by the
site itself: no network carries the call, and the parrot needs none (a call to its ID goes the network's way with no
network up; neither it nor its playback is dropped when one goes down: `rdof_t3_local_id`).

- A private voice call to its ID: the setup request (`EV_NET_SETUP`) isn't sent to the MQTT network or the master;
  the unit accepts it at its next tick, and the controller grants the call as one to the network.
- The MS's transmission on the payload channel is kept, not sent up (`rust/src/t3parrot.rs`, through parrot.rs,
  which regenerates its voice), then played back 2.5 s after it ends: a private call from the parrot's ID to the MS,
  through the network call path (the MS's check, then its grant), as a call from the network comes.
- One call at a time (one recording): another MS's call to it, until the first's playback ends, is refused busy
  (`WHY_BUSY`). The parrot takes its caller's channel at the grant. A caller that cancels, whose channel closes before
  it keys, or that has no channel 10 s after the accept, lets it go; a grant after that (a long queue) is taken while
  the parrot is free. A packet data channel to its ID is never the parrot's.
- A call to its ID on a channel it isn't taking (an MS talking back in the playback's hang time) goes to no network,
  its frames after the header too, until the channel's next call.
- The playback is the site's own: no network rule (config-v3.md 8.1) keeps it off.
- Only voice calls are the parrot's: packet data and ambient listening to its ID go where they would without it
  (radios send IP data to IPI, the IP gateway: ipgw.md).
- Tests: `host-tests/e2e_t3_parrot.sh` (an MS's call to it comes back, nothing of it to the master, though the rules
  keep private calls off the MQTT network; a second MS refused busy during the playback, taken after; the login
  closed during the playback; a site with no network; a `tg` parrot refused); rust `t3parrot` (a talkback kept off
  the networks, a cancel, the grant), `the_parrots_calls_outlast_the_network` (rust).

### 3.25 The voice CW ID

The `tier3` app's `cwid` (a callsign) with `cwid_mode` `dmr`; off by default. For a station that must identify: each
carrier sends the text as Morse inside a DMR voice call, on a free payload slot. The transmitter stays in DMR and the
TSCC never stops.
Code: `rust/src/t3voiceid.rs` (when, and the Morse), `t3unit.rs` (the bursts).

**On the air.** 4 idle bursts, 2 voice LC headers, voice superframes, a Terminator with LC. The LC is a group call from
`cwid_src` (default the gateway's `id`) to `cwid_tg` (default 9999999). The voice starts with a silent
superframe and ends in silence on a superframe's end. A dit is one voice burst: three AMBE+2 frames, 60 ms, 20 words
a minute. A six-character callsign takes about 5 s.

**The two frames.** Key up is the AMBE+2 silence frame. Key down is a fixed AMBE+2 frame of a 750 Hz tone at
-30 dBFS, 10 dB under average speech (`t3unit.rs:VID_TONE`). Both are constants: no vocoder is needed. A
decoder that has no tone frames (older mbelib) plays them as silence; the LC still names the source.

**No grant.** The TSCC says nothing about the call, so idle MSs stay on the TSCC. A receiver on the carrier as a
conventional channel hears it if it takes any talkgroup. Nothing heard on the slot's inbound is repeated meanwhile, and
nothing of the ID goes to a network.

**When.** Each carrier has its own last ID and its own activity. It owes an ID once it has sent anything since its
last one, idle bursts too:

- The TSCC's carrier always sends, except while the TSCC hibernates (section 3.12).
- An SDR keeps its other carriers keyed between calls, so they always send too (`rdof_t3unit_carrier_sent`).
- A payload carrier on a split half keys up for calls only, so it owes one after a call.

The timing is the settings', as for the CW ID (tier3-hat.md 3.9): the first free slot of the carrier from
`cwid_every_s` (600) less `cwid_early_s` (0) after its last ID's start takes the ID. An ID never cuts a call, so calls
that hold all the carrier's payload slots delay it, by up to the call timer and hang. To identify within 10 minutes,
set `cwid_early_s`: 60 starts at 9 minutes, and only calls that fill the carrier for all of the last minute make it
late; `timers.call_s` (180) and 20 s more covers those too, emergency calls aside. The log says "voice ID late" when
`cwid_every_s` passes with no free slot.

A due carrier's free slots are kept from calls until its ID starts; then only the ID's slot is. One carrier identifies
at a time. A call that finds no slot waits in the queue, or takes a composite TSCC's slot.

- An emergency call that waits cuts the ID, which goes again after 10 s.
- An ID the radio layer didn't send whole (a split half not up yet) goes again after 10 s.
- The first ID goes 5 s after the start.
- A network call that waits longer than `timers.net_queue_s` (2 s) for the ID's slot is dropped, as for any busy site.

**The TSCC's sleep** (`services.hibernate_s`, section 3.12):

- Before the TSCC goes to sleep, each carrier that owes an ID and last identified `cwid_sleep_s` ago or more (or not
  since the start) sends it, one at a time. Then the TSCC sends its notices and sleeps.
- That ID ends the transmission: the TSCC's bursts up to the sleep owe no other, nor do the calls' clears that run on
  past it.
- With a newer last ID, the TSCC sleeps at once: that ID covers the end, and nothing is owed.
- Asleep, a carrier owes an ID only if it still sends. An SDR with carriers 2 to 4 keeps them keyed, and carrier 1
  with them, so each identifies at its usual time while the TSCC sleeps.
- An ID doesn't wake the TSCC, and never keys its sleeping carrier from cold: a front end that places its slots anew
  would lose the ID's start. An ID to send again waits for the wake.
- Woken, a carrier sends no ID for 10 s: the MS that woke the TSCC goes first.

With `cwid_mode` `cw`, the default, a site on an MMDVM modem sends the ID in CW from idle instead
([tier3-hat.md](tier3-hat.md) 3.9). A `cfg` document that changes the mode to `dmr` gives `cwid` too.

Whether this meets a country's identification rules is for the licensee to judge. Not tested on air.

Host tests: `t3voiceid::tests::keying`, `t3tests::voice_id_*` (the sleep's too), `e2e_t3_hat_hibernate.sh` (both
modes on a modem), and `test_t3unit.c:test_voice_id`, which reads the Morse back off both carriers through an hour
of calls.

## 4. Settings (config-v3 `tier3` app)

The app takes the place reserved for it in config-v3.md section 6 ("a control frequency and a pool; it assigns its own
paths").

```json
{
  "frequencies": [
    {"name": "A-out", "freq": 438.75, "devices": ["pluto"]},
    {"name": "A-in",  "freq": 438.25, "devices": ["pluto"], "tx": false},
    {"name": "B-out", "freq": 438.6,  "devices": ["radio1"]},
    {"name": "B-in",  "freq": 438.5,  "devices": ["pluto"], "tx": false}
  ],
  "apps": [
    {"name": "site", "type": "tier3",
     "system": {"model": "small", "net": 5, "site": 3, "par": "ab"},
     "carriers": [
       {"out": "A-out", "in": "A-in", "chan": 1, "tscc": true},
       {"out": "B-out", "in": "B-in", "chan": 2}
     ],
     "registration": "open",
     "ms": "*",
     "private": "*",
     "tg": "1-999999",
     "wide_tg": "1-99999",
     "foacsu": false,
     "timers": {"hang_s": 3}}
  ]
}
```

| Key | Type | Default | Meaning |
|---|---|---|---|
| `system` | object | | `model` (`tiny`/`small`/`large`/`huge`), `net`, `site` within the model's ranges (table 1.5 of the digest: tiny 9/3 bits ... huge 2/10; SITE 0 is a site, as
in table 6.5 and the off-air captures), `par` (`a`, `b`, `ab`), `area_bits` (1..SITE bits, default all). The manager's `cfg` overrides it |
| `carriers` | array, 1-4 | | each: `out`, `in` (frequency names), `chan` (1-4094, the logical channel number in grants), `tscc` (exactly one carrier) |
| `registration` | `open`, `listed` | `open` | |
| `ms` | ID set | `*` | IDs that may register (with `listed`) and be served |
| `require_registration` | bool | true | Reg = 1 |
| `refuse_unlisted` | `denied`, `refused` | `denied` | |
| `private` | ID set | `*` | IDs that may make individual calls |
| `tg` | ID set | `*` | talkgroups usable at the site |
| `wide_tg` | ID set | `""` | talkgroups carried on the network (wide area); others stay local. A talkgroup the gateway's `rules` keep off every network leaves it ([config-v3.md](config-v3.md) §8.1) |
| `static_tg` | ID set | `""` | talkgroups the site always subscribes to on the network (as a Tier II repeater's `tg`) |
| `foacsu` | bool | false | full off-air call setup for individual calls |
| `dgna_from_ms` | bool | false | MSs may assign talkgroups to other MSs (DGNA, 3.17); off: Not_Supported. The site's own DGNA always goes |
| `ambient_listening` | bool | false | MSs may ask for the Ambient Listening Service (3.18); off: Not_Supported |
| `call_diversion` | bool | true | MSs may divert their calls to an MS or a talkgroup (3.18); off: Not_Supported |
| `data_gateway` | integer | 0 | the site's own data ID besides TSI (1-16776415): packet data to it, to TSI or to IPI goes to the site's IP gateway (3.16) |
| `timers` | object | section 3.8 | |
| `broadcast` | object | section 3.2 | `adjacent_s`, `chan_freq_s`, `local_time_s`, `call_timers_s`, `vote_now_s`, `ann_tscc_s` (0 = off, else 1-600 s; the last three off by default, section 3.11); `vote_blk` (2-10 TDMA frames, 6): VOTE_BLK after a Vote_Now; `priority` (0-7, 0): the site's priority for the Radiated Preference Strategy (table 6.81: 1 highest, 7 lowest, 0 non-preferred), sent as the confirmed priority with each neighbor and in `info` (section 3.11). Local settings: the manager's `cfg` doesn't carry them |
| `services` | object | | `emergency_preempt` (bool, false): clear a running call for a waiting emergency (section 3.9); `power_save` (0-7, 0): the largest PowerSave_RQ granted, 0 none; `power_save_awake_s` (0.1-60, 1); `power_save_group_hold_s` (0-10, 2): how long a group call waits for its sleeping members' wake frame (section 3.11); `mass_reg_at_start_s` (0-200000, 0): a mass re-registration at start within this time (section 3.11); `hibernate_s` (0 or 1-300, 0): T_BS_Inactive of the asynchronous TSCC, 0 never (section 3.12); `duplex` (bool, false): full-duplex individual calls (section 3.13); `composite_tscc` (bool, false): the TSCC's slot carries a call when no payload channel is free (section 3.19); `composite_late_entry` (bool, false): while that slot is lent, Late_Entry grants as P_GRANTs on it in its call's hang time (section 3.19); `composite_brandmeister` (bool, false): BrandMeister talkgroup calls may take that slot too (section 3.19); `payload_late_entry` (bool, false), `illegally_parked_s` (0-60, 0), `clear_lpcn` (0-4095, 0), `ack_before_grant` (bool, false), `ack_before_grant_gap_s` (0-2, 0.12): field-site behaviors on a payload channel (section 3.22); `transmit_interrupt` (bool, false): payload interrupt, ALS termination and the call timer de-key (section 3.20); `ip_address_upload` (bool, false): packet data to IPI uploads the IP address first (section 3.16), and IP connection advice at registration is offered (section 3.4; off, it gets IP_Connection_failed). Local settings only for now; the manager's `cfg` doesn't carry them |
| `auth` | `off`, `registration`, `required` | `off` | MS authentication (section 3.14): challenge MSs with a key at registration, or every MS. Local settings only; the manager's `cfg` doesn't carry it |
| `phone` | object | none | phone calls through PSTNI (section 3.23.6): `sip` (the account: `server`, `user`, `password` ...), `vocoder` (`host:port`), `ms`, `call_s`, `ring_s`, `vox`, `vox_dbfs`, `max_calls`, `enabled` |

Checks (refusals name the key): exactly one `tscc` carrier; every carrier's `out` on a device that transmits and its
`in` on a device that receives; the TSCC carrier's `in` and `out` on one full-duplex SDR, every carrier's `in` on that SDR, another carrier's `out` on
an SDR or a split TX half (one carrier a radio); or the TSCC's `out` on a split TX half (a radio in hotspot mode),
and then every carrier's `out` on its own radio and every `in` on one SDR, which sends none of them (the TSCC's
half must take the CACH with each burst: rdofradio checks at start); or, with that, the
TSCC's `in` on a radio in hotspot mode (a split's RX half), and then every carrier's `in` on its own radio, no radio a
half of two carriers. Carrier B out of the TSCC's SDR needs its `tx.carriers` at 2, which a
host's I/Q driver (`iio`, `soapy`, `sim`) takes when the site is all that SDR sends (the board's drivers send one);
rdofradio then wants both outs within its transmit stream's reach of one TX LO (9.4); `chan` unique; the `system` numbers inside the model's ranges; at most 4 carriers;
a frequency used by a `tier3` app can't be used by another app or a talk path.

Paths: the app offers one talk path, named after the app, with `trunk: true` in `info`. The slots are internal: the
network never addresses a slot, only the site.

## 5. The MQTT network (mqtt-net) for Tier III

mqtt-net format 3 is a draft, not released; the additions below go into it (docs/spec/fw/mqtt-net.md), not into a
format 4. Tier II nodes are unchanged except where marked "all nodes".

### 5.1 What is shared, what is added

| Concern | Tier II (today) | Tier III | Shared |
|---|---|---|---|
| Call messages | `tg/{tg}/{node}`, `pc/{dst}/{node}`, `dl/{node}` | the same; a trunk site publishes its payload channels' calls as any gateway does | yes, all of it |
| Which talkgroups reach a node | its paths' `tg` sets + ptt-held | its registered MSs' talkgroups + `static_tg` | yes: one subscription mechanism (`rdof_mn_sub_tgs`), a new source of talkgroups |
| Private call location | the router's last heard (passive) | registration records (explicit) | yes: one router table, two sources |
| Private call setup | none (the voice goes at once) | availability check over the network | the setup item; Tier II nodes answer it at once (section 5.4) |
| Node presence and description | `online`, `info` | `info` gains `trunk` | yes |
| Status | (legacy topic) | `node/{node}/status` with `trunk` | yes: the topic is defined for all nodes |
| Activity events | call_start, call_end, csbk, data ... | adds `reg`, `grant`, `queue`, `setup` | yes |
| Provisioning | none | `cfg/...` | yes: the topics are per node and per network, any node may read them |
| Commands | `node/{node}/cmd` (undefined) | defined (section 5.7) | yes |

### 5.2 Topics added

| Topic | Payload | QoS, retained | Publisher | Readers |
|---|---|---|---|---|
| `{root}/node/{node}/ms/{id}` | JSON registration record; empty payload deletes | 1, yes | the site holding the registration | router, dashboard, the site itself after a restart |
| `{root}/node/{node}/status` | JSON, every 10 s and on change | 1, yes | any node | manager, dashboard |
| `{root}/node/{node}/cmd` | JSON command | 1, no | manager | that node |
| `{root}/node/{node}/cmd/res` | JSON result | 1, no | that node | manager |
| `{root}/cfg/net` | JSON network provisioning | 1, yes | manager | every node |
| `{root}/cfg/node/{node}` | JSON node provisioning | 1, yes | manager | that node |
| `{root}/cfg/tg/{tg}` | JSON talkgroup definition | 1, yes | manager | nodes, router, dashboard |
| `{root}/cfg/ms/{id}` | JSON radio definition | 1, yes | manager | nodes, router, dashboard |
| `{root}/manager/{id}/online` | `1` / `0` (will) | 1, yes | manager | nodes, dashboard |
| `{root}/where/{id}` | (as today) gains `source`: `reg` or `heard` | 1, yes | router | sites (to drop a record a newer one replaced), dashboard |

Subscriptions added: a trunk site subscribes `cfg/net`, `cfg/node/{node}`, `cfg/tg/+`, `cfg/ms/+`,
`node/{node}/ms/+` (its own records, read back at start), `node/{node}/cmd`, and `where/+`. The router adds
`node/+/ms/+` and `cfg/ms/+`.

ACLs added: only the manager publishes `cfg/#` and `node/+/cmd`; a node publishes `node/{node}/#` (including its `ms`
records and `cmd/res`) and nothing under another node.

### 5.3 Registration record (`node/{node}/ms/{id}`)

```json
{"id": 3100123, "at": "2026-11-05T21:04:11.250Z", "exp": "2026-11-06T01:04:11Z",
 "how": "register", "tg": [91, 3100], "sub": 91, "area": 3}
```

- `how`: `register` (explicit), `call` (implicit, from a call request).
- `tg`: talkgroups the site will carry for it (subscription first, then its recent calls, then provisioning).
- Written on every change, and at most once a minute for a refresh; deleted (empty retained) on de-registration,
  expiry, Reg_Denied after a policy change, or when `where/{id}` names another node with a newer time.
- On a restart the site reads its own records back (the broker keeps them) and serves those MSs at once.
- With `--state-dir DIR`, rdofradio also keeps them in `DIR/<node>.records.json` (the site's name: two sites can
  share a directory): the same JSON, one record a line, rewritten (a temporary file, then renamed, by a thread of its
  own so a slow card never holds the site) a second after a record changes and when the site stops. At start the
  site reads them back, leaving out the expired ones, before the broker's. So a site with no network keeps its
  registrations through a restart; a directory on a RAM file system (under `/tmp`) keeps them until the host
  reboots. No one but the service user and root may write in the directory (a link: where it leads), as the files
  hold the MSs' keys: one of another user's isn't used (nothing kept, the settings cache nor the records), nor one
  anyone can write in or with the sticky bit (`/tmp` itself), which is left as it is; one of the service user's only
  its group can write in is made 0700. The files in it are opened without following links. A record keeps when its
  MS registered (`reg`); one without it shows its last heard time instead.
- The file also keeps each registered MS's talkgroup lists (3.17), after the records: `{"list": MS, "sub": [...],
  "dgna": [...]}`, a line each. They come back after their MS's record, less what the policy no longer allows; a
  list with no record is left out. The broker's records don't carry them. A list change (a registration's list, a
  DGNA the MS took) writes the MS's record again, so the file is written then. Test: `site_sends_dgna` (rust).

The router treats a record as a sighting with `source: "reg"`, at the record's time, that doesn't expire before
`exp`. A newer sighting anywhere (registration or heard traffic) wins; ties go to the registration.

### 5.4 Call setup across the network (the `setup` item)

New item type 0x0C, `setup`, 8 bytes:

| Offset | Field | Meaning |
|---|---|---|
| 0 | op | 1 `request`, 2 `accept`, 3 `reject`, 4 `alerting`, 5 `cancel`, 6 `answered` |
| 1 | reason | 0 ok; 1 `not_found`; 2 `busy`; 3 `no_answer`; 4 `refused` (by the MS or policy); 5 `not_supported`; 6 `congestion` (no channel); 7 `timeout` |
| 2 | flags | bit0 `foacsu`, bit1 `unconfirmed` (the answerer couldn't check: Tier II), bits 2-7 zero |
| 3 | service options | as C_RAND's (emergency, privacy, priority) |
| 4 | ref | u32 LE: the stream ID of the `request` this message answers (0 in a request) |

A setup message is a call message with no voice: header (PC, src, dst) plus one `setup` item, on `pc/{dst}/{node}`.
The router routes it like any private message (no router change for routing).

Flow, MS 3100123 at site A calls MS 3100456 at site B:

```
A: C_RAND(ind, 3100456) from 3100123   -> C_WACKD to 3100123
A -> pc/3100456/A   setup request, stream S, src 3100123, dst 3100456
router -> dl/B      (3100456 is registered at B)
B: C_AHOY to 3100456 ... C_ACKU(Message_Accepted)
B -> pc/3100123/B   setup accept, ref S        (B grants 3100456 a slot now)
router -> dl/A
A: PV_GRANT to 3100123                         (voice then flows as ordinary pc streams both ways)
```

Rules:

- The caller's site waits up to `setup_s` (5 s) for an answer, sending C_WACKD to its MS meanwhile; no answer:
  C_NACKD(MSaway_Refused) and a `cancel` out.
- `alerting` (FOACSU) keeps the wait going until `answered` or `tp_s`. The called MS's refusal goes out as `reject`:
  Equip_Busy as `busy` (the caller hears Called_Party_Busy), the rest as `refused` (Recipient_Refused). Test:
  `foacsu_across_sites` (rust t3tests: two sites with setups relayed; alerting then answered, refused, busy, no
  answer; no channel left open on either site).
- A `reject not_found` doesn't end the wait (with a flood, another node may still accept); the timer then ends the
  call as `not_found`. Any other reject ends it at once ([mqtt-net.md](mqtt-net.md) §9.4).
- **All nodes:** a Tier II gateway that gets a `request` on `dl/{node}` for an ID in its last-heard table on a path that
  can send answers `accept` with `unconfirmed` at once; without one it answers `reject not_found`. So a Tier III MS
  can call a radio on a Tier II repeater, and the voice goes as today.
- **Router:** a `request` for an ID it can't place gets `reject not_found` on `dl/{publisher}` from the router (the
  "early refusal"), unless its flood policy sends the request on, in which case the first `accept` wins and the
  caller's site sends `cancel` to any later acceptor.
- Voice after an accept: each site publishes its own MS's speech as an ordinary private stream; the router places it
  by the called ID as today. The setup's stream ID isn't reused for voice.
- A call from a Tier II radio (no setup) to a Tier III MS: section 3.6.

### 5.5 Group calls across sites

Nothing new on the wire. A trunk site publishes its payload channel's group call on `tg/{tg}/{node}` when the
talkgroup is in `wide_tg`; it subscribes to `tg/{tg}/+` for each talkgroup in its registration records and
`static_tg`. The broker delivers a call only to sites that subscribed, so a call reaches exactly the sites with
members, the Tier III subscription model, with no central table. Tier II repeaters carrying the same talkgroup take
part unchanged.

### 5.6 The trunk part of `info` and `status`

`info` (retained, schema 1 extended): the trunk path has `"trunk": true`, and is listed in `paths` even when its own
traffic goes to another network (BrandMeister, HBlink): the router places the site's registrations on it, and
refuses every setup for a node with none. Listed that way, its `tg`, `ptt` and `pc` are what the MQTT network's
`rules` leave it (worked out at load). It isn't listed when that network doesn't carry calls (`"calls": true`), or
when those sets take too many ranges (setup says so; the site runs as before); a path kept off the networks
(`"net": false`) isn't listed. A `trunk` object:

```json
"trunk": {"system": {"model": "small", "net": 5, "site": 3, "par": "ab", "area_bits": 5},
          "tscc": [{"chan": 1, "tx_hz": 438750000, "rx_hz": 438250000, "cc": 1}],
          "carriers": [{"chan": 1, "tx_hz": 438750000, "rx_hz": 438250000},
                       {"chan": 2, "tx_hz": 438600000, "rx_hz": 438500000}],
          "services": ["reg", "group", "private", "allcall"], "reg": true, "priority": 0}
```

`priority`: the site's `broadcast.priority` (0-7, table 6.81).

Neighbors: each site builds its Adjacent_Site list from the `info` of the other online nodes with a `trunk` object of
the same MODEL and NET, unless `cfg/node/{node}` gives `neighbors` explicitly. From each it takes the C_SYScode
(`system`), the TSCC (`tscc[0]`: `chan`; `tx_hz` and `rx_hz`, 50-999.999875 MHz, for Chan_Freq and VN_AP; `cc`) and
`priority` (the adjacent priority it radiates). Older `info` without them: no Chan_Freq for that neighbor, its color
code taken as the site's, priority 0 (section 3.11).

`status` (retained, every 10 s and on change), for all nodes; a trunk site adds:

```json
"trunk": {"connected": true, "regs": 41, "queue": 0,
          "channels": [{"chan": 1, "lcn": 0, "use": "tscc"},
                       {"chan": 1, "lcn": 1, "use": "call", "src": 3100123, "dst": 91, "group": true, "since": "..."},
                       {"chan": 2, "lcn": 0, "use": "idle"}, {"chan": 2, "lcn": 1, "use": "hang", "dst": 3100}],
          "counters": {"aloha": 0, "rand": 0, "collisions": 0, "grants": 0, "refused": 0, "queued": 0}}
```

`activity` events added: `reg` (`src`, `action` register/deregister/expire/deny/refuse/auth_ok/auth_fail/auth_none,
`tg`; section 3.14), `grant` (`src`,
`dst`, `group`, `chan`, `lcn`, `late`, `source` rf/net), `queue` (`src`, `dst`, `action` in/out/drop, `why`),
`setup` (`src`, `dst`, `op`, `reason`, `peer`). call_start / call_end on a trunk site carry `chan` and `lcn`.

### 5.7 Provisioning (`cfg/...`) and commands

Every document has `rev` (an integer the manager increases on each change) and `at`. A node applies a document only
when its `rev` is newer than the one it holds, stores it in its cache (rdofradio: `--state-dir`, file
`cfg-cache.json`; a board: NVS), and uses the cache when the network is down at start. Settings in the node's own
file are the base; `cfg` overrides them key by key; a key `cfg` can't change (frequencies, devices) is ignored and
reported in `cmd/res`.

`cfg/net`:

```json
{"rev": 12, "at": "...", "system": {"model": "small", "net": 5},
 "registration": "listed", "ms": "3100000-3199999", "refuse_unlisted": "denied",
 "private": "*", "wide_tg": "1-99999", "timers": {"hang_s": 3}}
```

`cfg/node/{node}`: `{"rev", "at", "site": 3, "area_bits": 5, "neighbors": [4, 7], "tg": "...", "static_tg": "...",
"timers": {...}, "enabled": true}`. `enabled: false` takes the site off the air (it withdraws the TSCC).

`cfg/tg/{tg}`: `{"rev", "at", "name": "County ops", "wide": true, "sites": "*", "ms": "*", "priority": 0,
"hang_s": 3}`. `ms` limits who may call or join it; `sites` where it may be used.

`cfg/ms/{id}`: `{"rev", "at", "name": "Unit 12", "enabled": true, "private": true, "wide_private": true,
"priority": 0, "emergency": true, "tg": [91, 3100], "auth_k": "0102030405060708090A0B0C0D0E0F10", "psn": "010203"}`.
`enabled: false` = Reg_Denied at every site, and an existing registration is removed. `tg` adds static talkgroups
for that MS. `auth_k` (32 hex digits) is its authentication key K and `psn` (6 hex digits, optional) its PSN
(section 3.14); a bad value refuses the document without quoting it.

Precedence: `cfg/ms` over `cfg/tg` over `cfg/node` over `cfg/net` over the settings file.

Commands (`node/{node}/cmd`, JSON `{"id": "c-123", "cmd": "...", ...}`; the result on `cmd/res` with the same `id`,
`ok`, and `error`):

| `cmd` | Arguments | Does |
|---|---|---|
| `deregister` | `ms` | removes the record; the MS registers again on its next access |
| `clear` | `chan`, `lcn` | ends the call on that slot (P_CLEAR) |
| `withdraw` / `restore` | | takes the TSCC off the air / back: no CSBKs or short LC; the carrier stays keyed with idle bursts |
| `resend_records` | | republishes every registration record |
| `status` | | publishes `status` now |
| `mass_reg` | `window_s` (0-200000, 0 cancels), `ms` (optional: one MS) | a mass re-registration (section 3.11) |
| `move` | `chan` (1-4094) or `site` (an adjacent site's C_SYScode), `ms` (optional: one MS) | C_MOVE: the MSs leave for the TSCC on that channel, or for that adjacent site's TSCC (section 3.12) |
| `auth` | `ms` | an authentication poll of a registered MS with a key (section 3.14); a failure removes its registration |
| `stun` / `revive` | `ms` | stun or revive an MS from the site; authenticated when the MS challenges the site (section 3.18) |
| `kill` | `ms` | kill an MS (always authenticated: refused without a key for it; section 3.18) |
| `dgna` | `ms`, `tg` (a list of 0-15 talkgroups) | DGNA_Address from DGNAI to the MS (section 3.17); `[]` sends ADRNULL, which clears what DGNA gave it |
| `radio_check` | `ms`, or `tg` (one talkgroup) | an unsolicited radio check (section 3.15): is the MS, or a member of the talkgroup, listening; on its payload channel (voice or data) when it's on one, else the TSCC; refused when no MS here has it; the outcome is logged |
| `clear_ms` | `ms`, or `tg` (one talkgroup) | a selective clear (section 3.15): P_AHOY sends the MS (or the talkgroup's members; not on a data channel) from its payload channel back to the TSCC; refused when it's on none |

### 5.8 Security

- Broker: TLS on the backbone (`transport: mqtt/tls`), a username and password per node, ACLs per role (mqtt-net.md
  section 11 plus section 5.2 here). Only the manager writes `cfg/#` and `cmd`; only the router writes `dl/#` and
  `where/#`.
- A node trusts `cfg` because of the ACL. Signed provisioning (a manager key, verified on the node) is a later step;
  the `rev`/`at` fields leave room for a `sig` field.
- The dashboard and REST API need a token (manager setting); TLS by a reverse proxy or the manager's own.
- MS authentication keys (`auth_k`) travel in the retained `cfg/ms` documents, which every node and the router read:
  the ACL and TLS are what keep them secret. A node keeps them in its provisioning cache. Per-node key documents
  (only the sites that serve an MS) are a later step.

### 5.9 Short data across the network (the `sdata` item)

New item type 0x0D, `sdata`, 12 bytes plus the data, the only item of its message:

| Octet | Field |
|---|---|
| 0 | op: 1 a message, 2 its result |
| 1 | what: 1 UDT short data, 2 a status, 3 a status poll, 4 DGNA (3.17), 5 a transmit interrupt (3.20), 6 a UDT short data poll (3.15), 7 a voice call's supplementary user data (3.21) |
| 2 | reason: a result's air reason (44h MS_Accepted, 47h a poll's answer, 60h Message_Accepted, or a C_NACKD reason) |
| 3 | value: UDT_Format, the status, or a poll's result: the polled status; a UDT poll: its C_RAND's Service_Options (the Polling Format), its result the polled data's UDT_Format |
| 4 | flags: bit 0 talkgroup, bit 1 emergency |
| 5 | the UDT's Pad Nibble |
| 6 | why: a result's setup reason (5.4: not_found, busy, no_answer, refused, timeout) |
| 7 | 0 |
| 8-11 | ref u32 (little endian): a result's message's stream ID |
| 12- | the data, 0-46 octets (UDT short data, DGNA, a UDT poll's result); a UDT poll: 1 octet, the UDTs asked for (1-4) |

For a padded UDT format (BCD, ISO 7- and 8-bit, UTF-16, mixed: annex B) the data is the message without its pad
octets; the receiving site pads it again for its blocks. An odd pad nibble (BCD) stays in the last octet and in
octet 5. The other formats go as their blocks hold them.

A message to an MS goes on `pc/{dst}/{node}` (the router places it by the newest record, as a setup request); to a
talkgroup on `tg/{tg}/{node}`, only for a `wide_tg` talkgroup or ALLMSID. The header has the caller as src, the
called as dst, a fresh stream ID, the group and emergency flags. The site that has the called MS delivers it
(3.15) and answers with a result on `pc/{caller}/{node}`: src and dst swapped, as a setup answer, ref the
message's stream. A talkgroup's message gets no result. A message for an MS not registered at the site is ignored
(another site may have it). Nodes without Tier III drop the item (never a stream).

A transmit interrupt (what 5, section 3.20) goes from the interrupter's site to the talker's on `pc/{talker}/{node}`:
src the interrupting MS, dst the talker (for status 123, an ALS call's called MS), value the status (125, or 123 to
end an ALS call), flags 0, data 4 octets: the call's destination
(u24 big endian: the talkgroup, or the individual call's other party) and 1 for a talkgroup call, 0 for an
individual call. The talker's site answers with a result (reason Message_Accepted, Not_Supported or
Perm_User_Refused), src and dst as in the message, ref its stream. The application can't send one.

A UDT short data poll (what 6, section 3.15) goes from the caller's site on `pc/{polled}/{node}` as a message: src
the caller, dst the polled MS, value the Polling Format (the C_RAND's Service_Options), data one octet, the UDTs
asked for. The site that has the polled MS sends its C_AHOY (source the caller) and takes the upload; its result
(reason Message_Accepted) carries the polled data as UDT short data does, value its UDT_Format, pad as above. A
refusal (the polled MS's C_NACKU, MSaway, Queued_busy timing out) comes back as its reason with no data. The caller's
site downloads the data to the caller. The application can't send one.

A voice call's supplementary user data (what 7, section 3.21) goes from the caller's site once it has the upload: on
`pc/{called}/{node}` for an individual call, as UDT short data (value its UDT_Format, pad as above), or on
`tg/{tg}/{node}` for a `wide_tg` talkgroup. The called MS's site downloads it from SUPLI and answers with a result as
for UDT short data; a talkgroup's gets none. The application can't send one.

### 5.10 Packet data across sites (the `data_pdu` item)

The code: `rust/src/t3pdnet.rs` (a relay per payload channel), the controller's part in `t3pdata.rs`, the network's
in `t3unit.rs`. Packet data to an MS registered at another site, and to a `wide_tg` talkgroup, crosses mqtt-net in
the `data_pdu` item every gateway already uses ([mqtt-net.md](mqtt-net.md) §4.2, §4.4): one message, part 0, the data
header as the MS sent it (F = 1) and the user data without serial numbers, CRCs or pad, on `pc/{dst}/{node}` or
`tg/{tg}/{node}`. The message header has the caller as src, the called party as dst, the group flag, and a fresh
stream ID. The only new field is the setup's flag bit 2, `data`.

Design: store and forward, a whole message at a time, with the confirmed-data procedure on each air link (hop by
hop), not block streaming with the far MS's answer carried back:
- 361-3 5.4: the sender waits T_RspnsWait for the response (annex A.1: 180 ms recommended), too short for a round
  trip through the broker to an MS on another site, its grant and its answer.
- 361-3 clause 5 leaves relaying between base stations out of scope, and mqtt-net.md 4.4 already answers confirmed
  data hop by hop for every gateway; a Tier III site does the same.
- 361-4 6.6.3.1.4: the TSCC checks the called MS before it gives the caller a channel. Across sites that check is
  the setup (5.4), so a channel is only granted for an MS that answered.
- 361-4 6.6.3.3.2.5: an MS goes back to the TSCC after a single item, so the two air links don't overlap in time
  anyway; the calling site has the whole message before the far site's MS is on its channel.
- The caller's ACK then means "the network has it" (Message_Accepted), as mqtt-net.md 4.4 says; what became of the
  message at the far site goes in `activity` as `data_result`.

Individual data, MS 3100123 at site A to MS 3100456 at site B:

```
A: C_RAND(0010b, 3100456) from 3100123    -> C_WACKD
A -> pc/3100456/A   setup request, flags data, stream S
B: C_AHOY(0010b, source 3100123) to 3100456 ... C_ACKU(Message_Accepted)
B -> pc/3100123/B   setup accept, flags data, ref S   (B holds the answer 30 s)
A: PD_GRANT to 3100123; takes the message on the channel, answers it (ACK, or SACK / NACK and the resends)
A -> pc/3100456/A   data_pdu, stream T        (the router places it by the record, as the setup)
B: PD_GRANT to 3100456 (no second check); sends the message, confirmed if it came confirmed
B: activity data_result (delivered, failed, no_response or unconfirmed; tries)
```

Rules:
- The calling site (3.16 step 1): a called MS not registered here goes out as a setup request when the site is
  connected and the caller's `wide_private` allows; the caller hears C_WACKD meanwhile. No answer in `setup_s`:
  MSaway and a `cancel` out. A reject's reason maps to the air's as for voice (`not_found` NoregMSaway, `busy`
  Called_Party_Busy, `refused` Recipient_Refused, `not_supported` Not_Supported, `congestion` SYSbusy, the rest
  MSaway). Every setup message of a data call has the data flag. Data needs no alerting; an `alerting` answer is
  ignored.
- On the channel the calling site takes the message itself: a confirmed one is answered on its air as 3.16 has it
  (the site is the receiver: ACK, SACK with C_RDATA, NACK), a repeat after a lost ACK (same source, N(S) and CRC-32,
  361-3 5.4.2.2) is answered again and not published twice. A message whose CRC-32 fails is not published.
- The far site answers a setup request with the data flag through the availability check (C_AHOY Service_Kind
  0010b, source the remote caller): `accept` (flags data) after C_ACKU, else `reject` with the reason; a busy or
  unknown MS, or no free data call, is refused at once. The accepted call waits up to 30 s for its data; a `cancel`
  ends it. The data then gets PD_GRANT at once (the check is done), or the open channel between the same two
  parties again.
- The far site sends the message on the channel after the grant's lead (360 ms: the grant twice on the TSCC, the
  MS's move), in blocks of the rate it came at, rebuilt with its own serial numbers, CRCs and pad. A confirmed
  message is sent as one, A set, and the site is the sender of 361-3 5.4: the SACK's blocks again after a C_HEAD with
  F = 0, all of them after a NACK or after 3 s with no response, 4 sends at most. An unconfirmed message goes once.
- Data with no setup before it (the IP gateway's replies, a Tier II gateway's data, a site whose setup was lost) gets
  the availability check at the far site first, then PD_GRANT. A data message for an MS not registered at the site
  is ignored (another site may have it).
- Talkgroup data from an MS on a `wide_tg` talkgroup: the calling site grants TD_GRANT as for any talkgroup, takes
  the message (no response: a talkgroup's data is unconfirmed) and publishes it on `tg/{tg}/{node}`. Each site that
  has the talkgroup (an MS registered with it, or ALLMSID) grants its own TD_GRANT and sends the message there.
- `data_result` (mqtt-net.md §7) goes in `activity` for each message sent from the network: `from` the publisher's
  node, `tries` its sends. The unit counts `data_out` (published), `data_in` (taken) and `data_dropped` (messages it
  couldn't take: parts, a header other than unconfirmed or confirmed, no room).
- The site's IP gateway (3.16) answers an MS at another site: `rdof_t3unit_data_tx` finds no record here and
  publishes the packet, from the gateway's source, as a `data_pdu` on `pc/{dst}/{node}`, with no setup.

A message crosses whole, up to 127 blocks (3044 octets at rate 1): `data_pdu`'s length field takes 65535 octets.

A multi-item call (PD_GRANT_MI) to an MS at another site: each item crosses as its own message, and the far site
grants the called MS single-item (PD_GRANT), so it returns to the TSCC after the item: the caller's P_MAINT that ends
the call (6.6.3.3.2.5) stays at the caller's site, and the far site would otherwise hold its channel for the data
hang time. A later item grants it again.

Not built: messages in parts (`data_pdu` part above 0 or the more bit: a data call's single item is one message, so
parts aren't needed for it), and a result back to the calling site (end to end delivery is the application's: 361-3
5.2). The site's own gateway sends no talkgroup data (the IP gateway answers MSs only; a datagram to 225.x.y.z from
the IP side isn't sent down to the talkgroup), so none crosses the network from it.

Network services: the router forwards the setup and `data_pdu` messages as raw bytes, so routing needs no change.
Their setup codecs read only flags bits 0-1 and refuse to encode bit 2; a service that decodes a setup and encodes
it again (none does today) would drop the data flag, and the far site would then take the request for a voice call.
The codecs should keep bit 2 (`data`).

### 5.11 BrandMeister (the site's own login)

A site can log in to a BrandMeister master, or any master that speaks the Homebrew repeater protocol (`homebrew`),
with or without the MQTT network. The network's `peer_ids` names the `tier3` app: the whole site is one repeater of
two slots on the master (DMRC slots `3`, the TSCC carrier's frequencies, the gateway's callsign and location). The unit
does it (`rust/src/t3bm.rs`, `rdof_t3unit_bm*` in `rdof/t3unit.h`); rdofradio owns the socket and the login
(`rdofnet_peer_t`). Homebrew carries two calls at a time, one a slot, and a site has more payload channels than
that, so the login's slots are virtual: a call goes up on whichever slot its talkgroup is on.

**Up.** A call on a payload channel that goes beyond the site (a talkgroup in `wide_tg`, or a private call whose
other party isn't here; never an all call or packet data) goes up as DMRD on a slot of the login:
- A talkgroup keeps one slot: the one in `ts1_tg` / `ts2_tg` if it's pinned there (a static of the login at the
  master, which the site never keys: a key-up airs on the network), else the one it was last keyed
  or heard on. The master carries a dynamic talkgroup on the slot it was keyed on, and one keyed on both would come
  down twice. When that slot is busy (a call up or down on it in the last second), the call stays on the site (`no
  slot` in the status, a log line). A talkgroup static on both slots goes up on either free one.
- A new talkgroup, or a private call: the free slot with fewer talkgroups on it.
- While the API's statics are read after a login (below), a call on a talkgroup not pinned stays on the site (`no
  slot`, a log line): a slot of its own choosing could double a static on the other.
- A talkgroup the master sends down on a slot the site didn't key is taken as on that slot: its calls go up there,
  and the site's dynamic on the other slot is dropped (TG 4000 on that slot; the slot's other talkgroups are keyed
  again). It may be a static there or a dynamic left from before a restart, whose timer runs out unseen; so the site
  keys it on that slot too, and again each `renew_s` (harmless on a static).

**Down.** A group call for a talkgroup in `wide_tg` that the site carries (its radios' subscriptions, `static_tg`)
is granted as a network call, as one from the MQTT network is; a private call to a radio registered here as an
implicit setup. A stream from the master starts with its first voice burst: its headers wait for it, and one that
ends with no voice (another site's key-up below) isn't played. A stream whose voice header's LC has the emergency
service option (bit 7) is an emergency call here, as one from the MQTT network that says so (it may pre-empt, 3.9);
one that starts without its headers isn't. Packet data from the master isn't carried. A call that
comes both ways (the MQTT network and the master: sites on both key the talkgroup on each) plays once, from whichever
came first; the other copy is dropped by its source, destination and kind. So does one the master sends down on both
slots of the login (the talkgroup is on both there, a static on each, say): a call takes one channel the TSCC grants,
so the copy on the other slot, with the same stream ID or its own, is dropped, and the talkgroup stays keyed on the
slot it came down on first.

**Private calls out.** A setup request (`EV_NET_SETUP`) for an ID not at the site, but for ambient listening, is the
master's to answer: with no MQTT network, or one that isn't connected, the unit accepts it at once and the call goes
up (setups waiting when the MQTT network drops go up then). With one (and rules that let the called ID on it), a
call a site there takes stays its: the master gets the call on a `reject not_found` (the router's early refusal, at
once) or when nothing answered 1 s before the caller's `setup_s` ends (half of it at most). A site the router took
the call to answers within its C_AHOY tries (`ahoy_tries` × `ahoy_every_s`, 3 s by default), accept or `no_answer`,
so `setup_s` stays longer than that. It can hold the request longer, with no answer meanwhile, when the called MS is
in power save or its composite TSCC is lent to a call: past `setup_s` the caller's site gives up on it (5.4), and
with a master the master takes the call. Every answer on `dl` comes from the router, so a router that floods setups
instead (where each gateway that hasn't heard the radio answers `not_found` at once) sends the call to the master
too while a site there may still accept it: with the master, keep the router's flood policy `drop`. Homebrew has no
call setup, so the master's side is OACSU: the called radio isn't asked first.

**Packet data out.** A packet data call to an ID not at the site (a radio's position to the master's service for
it, a text to its SMS service) is set up the same way. The site grants it, takes the MS's message whole and answers
it on the air (5.10's relay), then sends it up as DMRD data bursts: 15 preamble CSBKs, the data header and the
blocks, one every 60 ms, on the slot a new private call would take. The master answers data only after a long
preamble (brandmeister.md 7). One message goes up at a time, and never on a slot carrying a call: up to 2 more
wait their turn, each for 20 s. One that can't wait (the queue full, or 20 s gone) is said in the log and counted in
`data_dropped`, as are the message going up and those waiting when the login goes down. A call the master took
keeps its data going up for 30 s after its last message; a new setup between the two IDs asks again, so a call the
MQTT network takes after carries its data there. Data a call keeps off the MQTT network by the rules never goes there
when the login is down. Its answers down (a link ACK, a reply text) aren't carried yet: `data_dropped`. Test:
`e2e_t3_bm_data` (two messages at once; the login closed while they go up).

**Talkgroups (`activate`, on by default).** The master carries a dynamic talkgroup to a login once a call is keyed
on it there, for 15 minutes after the last. So:
- A talkgroup a radio registers to (or in `static_tg`), in `wide_tg`, that the site hasn't keyed: the site keys it,
  two voice headers and a terminator, no voice, from a radio registered to it. It keys it again `renew_s` (840)
  after the last call keyed on it here.
- A talkgroup no radio wants any more, with no call on it here for `unlink_s` (120): the site keys TG 4000 on its
  slot, from any radio registered here. Homebrew has no way to drop one talkgroup: 4000 drops every dynamic talkgroup on that slot, so the slot's
  others still wanted are keyed again. (A per-stream "stop sending" exists only on OpenBridge, not Homebrew.)
- The master answers TG 4000 with a spoken "unlinked", a private call from 4000 to the key-up's source. The site
  doesn't play the answer to its own 4000: the first from 4000 to that radio on that slot within 15 s, to its end.
  A radio's own 4000 still gets its answer, even within those 15 s.
- A static of the login at the master is never keyed: a key-up there only airs on the network. The site knows
  them from `ts1_tg` / `ts2_tg` and from BrandMeister's API: at each login and every `statics_h` (4) hours it reads
  the login's device profile (`/v2/device/{peer}/profile`: its staticSubscriptions and clusters, each a talkgroup
  and slot, and an autoStatic talkgroup on both slots; not timedSubscriptions, carried only in their window;
  rdofradio runs curl on a thread of its own, reading up to 256 KB) and treats those as pinned too (64 at most; more are logged and left out). A talkgroup can be
  static on both slots: a call down on either is the static's. A failed read keeps the last ones and tries again in
  10 minutes. After a login no talkgroup is keyed until the read answers or fails (25 s at most), so a static isn't
  keyed before it's known.
- A talkgroup the site keyed that comes down on the other slot, in a stream that starts 3 s or more after the site
  first keyed it on its own (one before is the old slot's), is static there at the master: calls go up on that slot
  and the site's dynamic is dropped. Calls up on it meanwhile don't put this off. With the API's statics read and it
  not among them, it's taken as the site's own dynamic left from before a restart, and renewed on that slot; with
  none read (`statics_h` 0, a Homebrew login), it isn't keyed again while it's heard. Test: `test_bm_statics`
  (test_t3unit.c).
- The master ignores a key-up, 4000 included, from a repeater's login ID: it takes a radio's. With `announce` off
  the source is always the login's owner: a key-up from a radio would route its private calls here. With no radio
  registered (`static_tg` alone) the source is the radio of the site's last key-up while it's still registered here,
  else the login's owner (its ID without a hotspot's two digits). A key-up from a radio gone elsewhere would bring its
  private calls back to this login. Test: `e2e_t3_bm_left.sh`.

**Radios (`announce`, on by default).** The master routes a private call to the login where the called ID was last
heard, and a Tier III radio that has only registered was never heard there. So a radio that registers is keyed from
its ID on TG 9 (the repeater's own, carried nowhere), headers and a terminator, once each `renew_s`.

**Rules.** The gateway's `rules` ([config-v3.md](config-v3.md) §8.1) reach the unit as ranges each network doesn't carry
(`rdof_t3unit_deny`: the MQTT network, the login; talkgroups, private calls by the ID called going out and calling
coming in). A call they keep off a network isn't sent there and isn't taken from it, a talkgroup kept off the login
isn't keyed there, and a setup for an ID kept off one isn't sent or answered there. The TG 9 announcement still goes.
The BrandMeister examples keep TG 2 on the MQTT network and TG 9 on the site.

**Status.** `rdof_t3unit_bm_json`: up, calls up and down, no slot, duplicates, not carried, key-ups heard, data
dropped, setups answered, activations, unlinks, and the talkgroups on each slot.

Not built: talkgroup packet data and short data through the master; ALS; a radio's late entry onto a slot whose talkgroup is
already keyed. Tests: `host-tests/e2e_t3_bm.sh` (two sites on fakebm; the rules keep TG 2 and 9 off it),
`e2e_t3_bm_mqtt.sh` (both networks), `e2e_t3_hat_bm.sh` (the duplex hotspot example, no SDR).

**On the real master (2026-11-20, master 3102, a hotspot login with no static talkgroups, one simulated radio on a
real radio ID, no RF).** The header-and-terminator key-up activates a dynamic talkgroup: TG 91's traffic came down
within seconds, and the device API listed it. TG 4000 on the slot dropped it; a key-up 1 s later on the same slot
activated the next talkgroup (TG 3100). The API's subscription list runs 50-70 s behind the master. Not checked
there: a private call routed by the TG 9 announcement.

## 6. Failure and isolation

### 6.1 What each failure costs

| Failure | Local registrations and calls | Wide-area calls | Recovers |
|---|---|---|---|
| Backbone link down (site broker up, or none) | keep working from the cache | stop; Active_Connection = 0; other sites see the node's will (`online` 0), stop routing to it, and drop its records from their routing | on reconnect: `info`, `status`, every registration record again |
| Manager down | keep working on the cached `cfg` | keep working | on return it republishes; nodes compare `rev` |
| Router down | keep working | group calls keep working (broker fan-out); private calls across sites fail with `no_answer` | a second router (`$share`) takes over (mqtt-net.md 9.1) |
| Site controller (rdofradio) restarts | the TSCC stops for the restart (a few seconds; MSs hunt and come back) | | reads its records back (5.3; with no network, from `--state-dir`) |
| Split radio (carrier B) lost | the site runs on carrier A's payload slot; B's slots are marked out of service | | when the radio returns |

### 6.2 State and the standby controller

- All state worth keeping is in the retained registration records (one per MS; also in `--state-dir`, 5.3) and the `cfg` cache. Calls in progress
  are not kept: a restart ends them (the MSs return to the TSCC on TV_Inactive).
- A standby controller is a second host with the same settings and `"standby": true` in the tier3 app (or
  `{"takeover_s": 13, "fence_s": 9}`, the defaults; `fence_s` 9-60, `takeover_s` at least `fence_s` + 3). Both run
  the same way; the broker decides which is on the air. Each host is told apart by its hardware ID (`rdofmq_hwid`,
  `RDOF_HWID` in the environment for tests). Built in rdofradio (`rdofradio_t3_standby`, `--sim-air`, the SDR, the
  radios-only site and the MMDVM HAT site); the board's firmware has none.
- Before its devices open, a standby connects as `rdof-standby-{node}-{hw}` and beats its ID on `node/{node}/standby`
  every 0.5 s (its will: `- {hw}`, keepalive 5 s). It hears its own beat back (the broker's path proven) and the
  beat of the controller on the air on `node/{node}/hold` (`on {hw}`, every 0.5 s).
- It claims the node when the path is there and either the `on` beat has stopped `takeover_s`, or the node's
  `online` is 0 (the active controller's will; a crash closes the socket, so this is about a second) and no beat since.
  A claim is `claim {hw}` on `hold` for 1.5 s; an `on` beat or a lower ID's claim meanwhile sends it back to waiting.
  Then it starts as any site does, reading the records back.
- Fencing: the controller on the air, once it has heard a standby, goes off the air when the standby's beat is gone
  `fence_s` without its will: either it lost the broker (the standby takes over at `takeover_s`, after the fence) or
  the standby went silent (its will comes 7.5 s on, before the fence). It raises SIGTERM and exits 75; its
  supervisor starts it again, as the standby. Its own connection's keepalive is `fence_s` + 1, so its will can't
  beat the fence. A controller on the air that hears another's `on` beat with a lower ID goes off the air too.
- Without a broker no controller claims the node, and a controller on the air without a standby stays on the air.
- Failover: about 2.5 s after a crash (the will), `takeover_s` + 1.5 s after a host or its link goes silent.
  `host-tests/e2e_t3_standby.sh` runs a pair through a crash, a broker stop and its return; the controller that takes
  over holds the first's MS record (read back from the broker) with its own.
- A site broker: optional. With one at the site (bridged to the backbone, `DMR/#` both ways except `cfg/#` and
  `node/+/cmd` inbound only), the site's own controller, records and provisioning cache keep working with the
  backbone down, and a standby controller at the site works too.

## 7. The road to roaming (multi-site)

Built: everything a second site needs, because each record, topic and message is already global.

| Step | What 361-4 provides | Where it lives |
|---|---|---|
| A radio finds a neighbor | Adjacent_Site and Vote_Now broadcasts, Chan_Freq for the neighbor's TSCC channel, the sites' priorities (section 3.11) | each site, from the others' `info` |
| A radio moves | it registers at the new site (new SYS_AREA) | the new site writes `node/{new}/ms/{id}`; the router's `where/{id}` moves; the old site sees `where` and deletes its record |
| A group call reaches the new site | the record's talkgroups | the new site subscribes; the broker delivers |
| A private call reaches the moved radio | the setup request | the router places it by the newest record |
| A call in progress | Tier III has no handover | the radio re-registers and late-enters from the repeated grant |
| The network splits | | each part serves its own; on rejoin the newest record wins |

Later steps, none needing a redesign: registration areas spanning several sites (`area_bits` smaller than SITE), a
home registry and per-radio permissions checked across sites (the manager already holds them), C_MOVE for load
sharing, the priorities from the manager (`broadcast.priority` is a local setting now).

## 8. Site controller API (`rdof/t3.h`)

The Rust exports a C API (the repo's convention: the header is the contract; structs mirrored `#[repr(C)]`). The
t3 structs aren't in `rust/src/layout.rs` (a legacy-only module): `rdof_t3_layout()` reports their sizes and
alignments and `host-tests/test_t3.c` compares them with the header's. The exact API is `common/include/rdof/t3.h`;
the sketch below is the design, which the header extends (`rdof_t3_net_private_end`, `rdof_t3_record`,
`rdof_t3_subs`, `rdof_t3_entropy` (the challenges' random source, section 3.14), short data's `rdof_t3_sd_*`,
packet data's `rdof_t3_rx_data` and `rdof_t3_pd_send`, the MS simulator's `rdof_t3ms_*`).

```c
typedef struct rdof_t3_site rdof_t3_site_t;          /* opaque, caller allocates rdof_t3_site_size() bytes */

size_t rdof_t3_site_size(void);
bool   rdof_t3_init(rdof_t3_site_t *s, const rdof_t3_cfg_t *cfg, char *err, size_t cap);
bool   rdof_t3_reconfigure(rdof_t3_site_t *s, const rdof_t3_cfg_t *cfg, char *err, size_t cap);

/* time: the TSCC's outbound slot counter k (TS1 = even), and the wall clock in ms */
void   rdof_t3_slot(rdof_t3_site_t *s, int64_t k, int64_t now_ms, rdof_t3_slot_out_t *out);

/* inbound: a PDU with a good CRC (10 bytes, dt CSBK / MBC header / MBC continuation / UDT), or a burst with a good
 * sync and a bad CRC on the TSCC (counts a collision) */
void   rdof_t3_rx_pdu(rdof_t3_site_t *s, int ch, int64_t k, uint8_t dt, const uint8_t pdu[10], int rssi);
void   rdof_t3_rx_bad(rdof_t3_site_t *s, int ch, int64_t k);
/* payload channel activity: voice header, voice, terminator, lost, with the addresses the LC gave */
void   rdof_t3_rx_voice(rdof_t3_site_t *s, int ch, int64_t k, uint8_t what, uint32_t src, uint32_t dst, bool group);

/* network */
void   rdof_t3_net_group(rdof_t3_site_t *s, uint32_t stream, uint32_t src, uint32_t tg, uint8_t flags, int64_t now_ms);
void   rdof_t3_net_group_end(rdof_t3_site_t *s, uint32_t stream);
void   rdof_t3_net_setup(rdof_t3_site_t *s, const rdof_t3_setup_t *m, int64_t now_ms);
void   rdof_t3_net_private(rdof_t3_site_t *s, uint32_t stream, uint32_t src, uint32_t dst, int64_t now_ms);
void   rdof_t3_net_link(rdof_t3_site_t *s, bool connected);
void   rdof_t3_neighbors(rdof_t3_site_t *s, const rdof_t3_neighbor_t *n, int count);
void   rdof_t3_where(rdof_t3_site_t *s, uint32_t ms, bool here, int64_t at_ms);

/* provisioning and state */
void   rdof_t3_policy(rdof_t3_site_t *s, const rdof_t3_policy_t *p);   /* ID sets compiled by the caller */
void   rdof_t3_ms_policy(rdof_t3_site_t *s, uint32_t ms, const rdof_t3_ms_policy_t *p);
bool   rdof_t3_load_record(rdof_t3_site_t *s, const rdof_t3_record_t *r);
void   rdof_t3_withdraw(rdof_t3_site_t *s, bool off);
bool   rdof_t3_command(rdof_t3_site_t *s, const char *cmd, uint32_t arg1, uint32_t arg2); /* also stun, revive, kill */

/* outputs: drained after each call */
bool   rdof_t3_event(rdof_t3_site_t *s, rdof_t3_event_t *ev);
void   rdof_t3_status(const rdof_t3_site_t *s, rdof_t3_status_t *st);
```

`rdof_t3_slot_out_t` holds, for slot k: the TSCC PDU (`dt`, 10 bytes) when k is a TSCC slot, the AT bit for the
CACH at k+1, the 28-bit short LC for the 4-slot cycle when k % 4 == 0, and for each payload channel a control PDU to
send instead of voice or idle (P_CLEAR, P_GRANT) if any.

Events (`rdof_t3_event_t`, a tagged struct): `CH_OPEN` (ch, call: src, dst, group, kind, emergency, source rf/net,
stream), `CH_CLOSE` (ch, why), `NET_PUBLISH_SETUP` (setup message), `NET_SUBS` (the talkgroup set changed),
`RECORD` (write or delete a registration record), `ACTIVITY` (reg/grant/queue/setup event fields; `ACT_SUPP`, a
supplementary service's result, 3.18; `ACT_HEARD`, a C_RAND heard and whether an answer was queued; `ACT_ANSWER`, the
answer going out with its reason and the slots since the request; these two only feed the web view, never the
network), `NET_DROP` (a
network stream won't be carried), `LOG` (a short text line).

Capacities (compile-time constants, `rdof_t3_limits`): 1024 registration records, 8 talkgroups each, 8 payload
channels, 16 queued requests, 16 pending setups, 16 network streams, 32 neighbors. About 80 KB.

Determinism: the controller's randomness (backoff choice is the MS's, not the TS's; the TS has none today) is
seeded by the caller, so tests are repeatable.

## 9. Radio layer (C)

### 9.1 SDR modem: the slot source

A new hook on `rdof_sdrmodem_t` for role 0 (duplex):

```c
typedef struct {
    /* fill slot k's burst (33 bytes) and its CACH fields; false = use the modem's own queue/idle for that slot */
    bool (*slot)(void *ctx, int64_t k, uint8_t burst[33], int *at, uint32_t *short_lc28_or_neg);
    void *ctx;
} rdof_sdrmodem_source_t;
void rdof_sdrmodem_set_source(rdof_sdrmodem_t *m, const rdof_sdrmodem_source_t *src);
void rdof_sdrmodem_hold_key(rdof_sdrmodem_t *m, bool on);   /* stay keyed with no traffic (a TSCC) */
```

`queue_duplex` asks the source for each slot k before it looks at the FIFO; the short LC from the source replaces
the latch at k % 4 == 0; AT comes from the source instead of the busy mask. The modem keeps its own timing; k is its
slot counter (the same numbering its inbound timing uses, so an inbound burst's slot maps back to k). The source is
called about one slot plus the TX lead ahead of air: the controller decides a slot about 100 ms before it goes out.

### 9.2 Payload channels

`rdof_t3rf_ch_t` (portable; Rust, `rust/src/t3rf.rs`): per payload channel (carrier, LCN):

- inbound bursts (from the receiver, MS sync) on an open channel: regenerated (`rdof_duplex_data`, `rdof_voice_regen_*`)
  and queued for the outbound slot one frame later; voice activity to `rdof_t3_rx_voice`; CSBKs (P_MAINT) to
  `rdof_t3_rx_pdu`; the frames to the mqtt-net uplink (with the site's path) when the call is wide-area;
- packet data (3.16): data headers and blocks repeated the same way; the unit counts each message
  (`rdof_t3_rx_data`) and, when the site is a party, hands the bursts to its `data` hook instead of the uplink; the
  site's own data goes on the queue with `rdof_t3rf_data` (`rdof_t3rf_room` says how much fits);
- network bursts for the channel's call (from the mqtt-net downlink or the BrandMeister login, after a 240 ms
  prebuffer) queued the same way, unless RF holds the channel. Gaps never put an idle burst in a call, since the radio
  ends the call there:
  - a burst the network lost (its voice position skipped) goes out as silence in its place, so the superframe stays
    whole (`net_filled`);
  - a late burst (the queue runs dry mid stream) goes out as silence in its place, and the stream then runs a burst
    behind, up to `RDOF_T3RF_NET_SHIFT_MAX` (480 ms); past that, the late burst is dropped when it comes
    (`net_late`). While behind, with more than the prebuffer queued, a silent burst from the network is dropped to
    catch up (`net_trimmed`);
  - a stream that stays quiet gets `RDOF_T3RF_NET_GAP_MAX` silences (360 ms), then idle until its terminator or its
    end;
- an LC the layer makes itself (voice joined late from RF, with no header heard; network voice without an LC) has
  the call's addresses and its Service Options from `rdof_t3rf_ch_t.so`: Emergency (80h) for an emergency call,
  Broadcast (08h) for an all-call or a broadcast call (361-2 5.3.2.1, 5.3.3.1, table 7.11). The unit sets `so` from
  the controller's EV_CH_OPEN `svc`, and again from a grant's activity event (an emergency request makes an open call
  an emergency call, 3.9). An LC heard from the talker goes out as heard;
- the controller's payload PDUs (P_CLEAR) take precedence over voice;
- after a voice call's terminator, the call hang time: the terminator's LC again in each free slot
  (`RDOF_T3RF_HANG`, `hang` and `hang_lc`; 361-1 5.2.1.4), until voice comes again or the channel closes. When RF
  voice is lost (no terminator) or the network's stream ends without one, the layer queues a terminator with the
  stream's LC first. A full-duplex call has none;
- idle bursts fill otherwise;
- voice activity to the controller: the header, each voice sync burst (once a superframe, so a long call isn't taken
  for a lost one), the terminator, or lost;
- a Reverse Channel PDU for the other slot's talker (`rdof_t3rf_rc`, from `rdof_t3_ch_out_t.rc`) goes once into the
  next voice burst F or idle burst, 360 ms apart, not right after a terminator (section 3.9); in hang time an idle
  burst carrying it takes one hang time terminator's place (361-1 5.1.5.2);
- a full-duplex call's channels (`rdof_t3rf_duplex`, section 3.13): the carrier's inbound slots read in offset
  timing, each channel's regenerated inbound queued on the other's outbound.

Outbound sinks: carrier A's channels are read by the slot source (9.1); carrier B's by its own modem's slot source
when the SDR sends it (9.4), else they go to the split radio's TX half
(`rdof_split_t`) in the scheduled stream (SET_ROLE stream 1, TX_SCHED): each burst tagged with its slot counter,
sent at least the half's guard (INFO 12, 55 ms on an HR_C7000) before air, so there is no FIFO prebuffer and the
repeat delay is the same as carrier A's; DMR_SHORTLC with P_SYS_Parms. A half without the scheduled stream (INFO
caps bit 0 clear) falls back to the FIFO (DMR_DATA1/2, `split.prebuffer`, default 3 = 180 ms).

### 9.3 Receive

The SDR's receiver channels A-in and B-in feed the trunk layer straight from `rdof_sdr_rx_t.on_burst` (with the
burst's family, CC, slot and position), not through the modem's 34-byte DMR_DATA path:

- A-in TS1 (the TSCC inbound): CSBK / MBC / UDT with a good CRC to `rdof_t3_rx_pdu(ch 0)`; a data-sync burst with a
  bad CRC to `rdof_t3_rx_bad`.
- A-in TS2, B-in TS1/TS2: to their payload channel (9.2).
- The slot of a carrier A inbound burst comes from the modem's own outbound timing (inbound slot n is under outbound
  slot n, aligned timing); carrier B's from its own modem's outbound timing when the SDR sends it, else from the
  split radio's epoch, as the split repeater does.

### 9.4 rdofradio

- The core is `rdof/t3unit.h` (Rust, `rust/src/t3unit.rs`, in `rdof_common` with the `tier3` feature): the
  controller run ahead of the air into a ring of slots, the radio layer, and mqtt-net, with no I/O of its own
  (publish, subscribe, log, cache and random numbers are callbacks). `rdof_t3unit_t` is opaque: the caller allocates
  `rdof_t3unit_size()` bytes, which hold mqtt-net's uplinks and downlink at the sizes C gives
  (`rdof_mn_up_size`, `rdof_mn_down_size`), and reads it through accessors (`rdof_t3unit_cfg`, `_mc`, `_rf`,
  `_counts`, `_peers`, `_neighbors`, `_tg_policies`). `sdr/cli/rdofradio_t3.c` gives it libmosquitto, the clock and the device; the host tests give it an
  in-process broker (`host-tests/test_t3unit.c`).
- The web view (`rdof_t3unit_web_json`, `rust/src/t3watch.rs`): the registered MSs and what each is doing
  (`Site::radio_view`), and the last 128 activity entries kept as 32-byte records, written as JSON only when asked.
  rdofradio built with the host web server publishes it as `GET /api/trunk`, the page's Trunked site tab
  ([interfaces-http.md](interfaces-http.md) §7b).
- `--config` with a `tier3` app: rdofradio opens the SDR full duplex for carrier A. The Tier III unit is the SDR
  modem's slot source (`rdof_sdrmodem_set_source`) and the modem stays keyed (`rdof_sdrmodem_hold_key`); the repeater
  still runs as the modem's client to set it up, its output shadowed by the source. What the SDR hears on carrier
  A's `in` goes to the controller with the slot its timing gives (`rdof_sdrmodem_inbound_k`).
- The trunk's slot k is the UTC slot number, floor(UTC ms / 30). Carrier A's modem slots are moved onto it by an even
  offset taken at the first slot the modem asks for (again if its slots restart), so the modem's TS1 is LCN 0. The
  carriers aren't slot-synchronized (`site_sync` 0: the payload warm-up).
- `--tier3 FILE` with `--mmdvm PORT`: a one-carrier site out of a duplex MMDVM modem, alone or with an
  SDR receiver hearing its out and in; the trunk's slots follow the modem's own clock, placed by when each burst is written (inside the
  lead windows that set each CACH's AT), the modem keyed once by a write and held by `GET_STATUS`
  ([tier3-hat.md](tier3-hat.md)).
- Carrier B, the first build's second carrier, is a split TX half on its radio's port (`rdof/sdr/t3split.h`,
  `rust/src/t3split.rs`): one split of `rdof_sdrsplits` with the SDR's receiver as its RX half. Before the receiver
  starts, rdofradio brings the half up and sends the carrier's settings (`SET_CONFIG`, `SET_MODE`, `SET_FREQ`; no
  answer in 8 s, or a NAK, and the site doesn't start), then aligns the half's slot counter to UTC from the host's
  clock (`rdof_split_set_utc`, again each minute) with the scheduled stream. The main loop's 20 ms poll pumps it
  (`rdof_t3unit_split_pump`: the controller 4 slots ahead, then `rdof_t3rf_split_pump`): keyed while the
  carrier has a call, `TX_SCHED` for each traffic or control burst on its UTC slot, the short LC when it changes. The
  receiver gets a channel on carrier B's `in` when the settings have none; its bursts go to the split's RX half, which
  labels each with its slot, and come up with the UTC slot of that parity nearest the burst's position. A split
  half is carrier B of two only (three or more carriers are all the SDR's), and a carrier's `out` on another SDR is
  refused.
- A split carrier is keyed only once its half is on the UTC grid (`rdof_split_align_pending`; a half that can't
  align uses the FIFO at once). Scheduled, a fresh key-up's first two slots fall inside the half's guard: they are
  taken from the controller (a payload channel's warm-up idles) but not sent. A half that takes the CACH with each
  burst (`RDOF_OPS_CACH`, proposed for the split protocol) gets every slot while
  keyed, idle ones included, each with the CACH the controller's AT and short LC make (`rdof_t3rf_cach4`): the TSCC's
  carrier can then go out of a split radio. The TSCC's carrier on a split is never idle, so it stays keyed; held keyed
  off the grid, it releases the key so the half can return to the grid. `rdof_t3split2_tests`: both carriers on fake
  split halves, the TSCC's with the CACH op (every slot aired with a CACH; AT, TC and short LC as the controller's; the
  MSs register and call from the halves' air), carrier B's without (its idle slots left to the half).
- A carrier on two radios, no SDR: a split TX half sends its `out`, a split RX half (a radio in hotspot mode, role
  RX) hears its `in` (`rdof_t3split_init_radios`; the split's radio index 2i+1 its RX half, `to_rx_radio`). The RX
  half's bursts come as `DMR_DATA` labeled TS1/TS2 from its own epoch (the split's `SET_EPOCH`, the UTC slot the TX
  half aligns to). Each burst's UTC slot: with RX_META (INFO capability bit 3, asked for in `SET_ROLE`'s options) the event before the burst gives its slot number from E, read signed (a burst from
  the slot before a new E, reported after it, is -1), the split adds the counter of E and sends it up with the burst
  (`rdof_t3split_take_at`: `RDOF_SPLIT_META_COUNTER`, `_UTC` when the TX half was on UTC when E was taken), and the
  host unwraps it near the slot it came in (`rdof_t3split_unwrap`). Without RX_META, the slot of its label's parity
  just over when it came (`rdof_t3split_parity_slot`): right while the radio reports within a slot of the slot's end.
  `rdof_t3split3_tests`: one carrier on a fake TX half and a fake RX half, each on its own modem clock and rate,
  three MSs registering and calling through them, every heard burst on the slot it was sent in, with RX_META and
  without.
- Carrier B on the SDR (its `out` among the SDR's `transmits`, `tx.carriers` 2): a second duplex `rdof_sdrmodem_t`, set
  up as the repeater sets carrier A's (`SET_CONFIG`, `SET_FREQ`, `SET_MODE`, no role) with the unit's carrier 2
  (`rdof_t3unit_slot(u, 1, k, ...)`) as its slot source. Carriers 3 and 4 (`tx.carriers` 3, 4) are the same, each its
  own modem on the unit's carrier c; what follows for carrier B holds for each. It gets the same slot grid as carrier A
  before each pull (`rdofradio_utc_apply`), carrier A's TX delay and ppm, and is keyed with it, so both modems' slot k
  is the same UTC slot (off the grid both take the same offset, being keyed on the same sample). Its I/Q for the same
  positions is added to carrier A's and the sum halved (`rdof_sdrmodem_pull_mix`): each carrier at half amplitude, 6 dB
  under one alone, and the sum can't pass full scale (each modulator's output is at most 1). With N carriers each is
  summed in with weight 1/(j + 1) after j (`rdof_sdrmodem_pull_mixw`), every carrier ending at 1/N: 9.5 dB under one
  alone for three, 12 dB for four. The TX LO sits mid-way between the lowest and highest outs (`--tx-lo` unless given),
  fixed for the run; no carrier's tune moves it. Every out must lie within 0.4 of the stream's rate less 12.5 kHz of it,
  else the start is refused with the span, the LO, the reach and the rate. A bench job that moves the LO silences
  carrier B until it's back. What the receiver hears on carrier B's `in` goes to the unit's carrier 2 with the slot
  carrier B's modem's timing gives (`rdof_sdrmodem_inbound_k`); the modem hears it too (its AT). The status page names
  carrier 2's sender and frequencies and counts its bursts; the stop line gives its pull time.
- With `--fpga-duc` and carrier B on the SDR the transmit stream is 384 kS/s (the device's rate a multiple of it, R 17
  at least: 6.528 MS/s or more), and the outs within a sixth of it (64 kHz) of the LO. The interpolator is a plain
  order-3 CIC (no compensation): a carrier f off the LO comes out down by about 3 · 20 log10 |sinc(f / fs)| (fs the
  stream's rate) and its first image, at f less fs, by the same at that offset. At 384 kS/s, 62.5 kHz off: the carrier
  1.1 dB down (0.9 to 1.4 across a DMR signal's ±6 kHz), the image 43 dB under it (40 to 46). At 192 kS/s the carrier
  would be 4.7 dB down and the image only 19 dB under it (15 at the far edge), 129.5 kHz from the LO on the other
  side: so not 192. The droop is the same for both
  carriers (equal offsets), so they stay level with each other. Without the interpolator the ARM's stream runs at the
  device's rate and the reach is the wider 0.4 rule.
- CPU on the host (an Apple M-series, `test_two_carriers`, 4096-sample pulls): at 192 kS/s about 0.5 ms a pull for
  carrier A's modem and 0.6 ms for carrier B's with the sum, 2.4 and 2.9% of real time; at 384 kS/s 0.46 and 0.57 ms,
  4.3 and 5.4%. A Zynq-7010's A9 at 667 MHz is several times slower; not yet measured there.
- `--state-dir DIR` (made if missing, mode 0700): the `cfg` cache (`cfg-cache.json`, one document a line, rewritten on each
  change) and the registration records (`<node>.records.json`, 5.3).
- `--sim-air N`: no SDR, no split radio: the Tier III unit runs against the MS simulator (`rdof/t3sim.h`, in Rust
  `rust/src/t3sim.rs`: N radios, `--sim-id`, `--sim-tg`, `--sim-talk S`, timed actions from `--sim-script FILE`),
  through the full burst path (the simulator's PDUs are built into bursts and parsed back), with real mqtt-net, slot
  k = wall clock ms / 30. Two rdofradios with `--sim-air` and different `site` numbers make a two-site system on one
  computer.
- `--air-ms N` (on a device): N simulated MSs (`--sim-id` on, `--sim-tg`, `--sim-talk S`, `--sim-script FILE` as
  `--sim-air`) beside the real radios on carrier 1. Each slot they hear the outbound burst the site sends, decoded as a
  radio would, and what they send goes to the site as if heard on carrier 1's inbound (one a slot; no RF). A real radio
  then has partners on a one-radio bench: it follows their group calls, takes their individual calls (availability
  check included) and calls them. The bench's `site` op runs such a site and passes them lines (bench-api.md
  14.13). With mqtt-net they also take commands on `ROOT/node/NODE/air-ms`, a script line
  without its time (`1000001 private 1000003 5000`, `1000001 group 1 3000`, `1000002 register 1`, `1000001 status
  1000003 5`, `1000001 gstatus 1 5`, `1000001 sdm 1000003 hello`, `1000002 gsdm 1 hello all`: a status 0-127, short
  data as ISO 8-bit text up to 46 characters; `1000001 data 1000003 hello`, `cdata` (confirmed), `1000001 gdata 1
  hello all`: a packet data call whose one message is a text message (361-3 5.7.1: UTF-16BE, up to 64 characters,
  or `*N` for N generated ones, up to 746: one 1520-octet datagram; the receiving MS logs the first 80 and whether
  all of it is the pattern; `1000001 cdata 16776899 @192.0.2.10 ping` sends to that address, a host through the
  site's IP gateway, in place of the ID's; `1000001 missack 1`: it doesn't hear the next ACK to its confirmed data,
  and sends the message again)
  in a UDP/IPv4 datagram from port 5016 to 5016, 12.x.y.z the MS's address (its ID in the low 24 bits) and 225.x.y.z
  a talkgroup's, sent as rate 1/2 blocks; `data34`, `cdata34`, `gdata34` the same in rate 3/4 blocks, `data1`,
  `cdata1`, `gdata1` in rate 1; `1000001 setstatus 12`: the status it answers a poll with, else the last it sent, 0
  at start; `1000001 setsupp TEXT`: supplementary user data its voice, packet data, short data and status calls carry from now on, up to 46 octets,
  none without TEXT, 3.21). Their state changes go to the log (`air MS ID: ...`), and so does the short data,
  supplementary data and packet data they take (the text; a UDP datagram's addresses and payload, decoded when it's
  a text message on port 5016). They take data at any rate, as a radio sends it (a real radio's confirmed IP data is
  often rate 3/4): the outbound's data blocks decoded (BPTC, the trellis, or as is at rate 1), the CRCs checked, a
  confirmed message answered with an ACK, a NACK or a SACK and its retry taken (3.16). `egroup TG [TALK_MS]` is a
  group call with the Emergency service option (3.9); an MS listening to a call when it's due leaves that call for
  the TSCC, as a radio's emergency key does. `ID off`, `ID on`: the MS switched off (it neither hears nor sends, so
  it misses grants) and on again, where it was. Tests: `rdofradio_e2e_t3_airms`; `rdofradio_e2e_t3_preempt`
  (pre-emption on a one-carrier site: the talker ceases on the RC, the emergency call gets TS2);
  `rdofradio_e2e_t3_late` (late entry on a lent composite slot, 3.19); `rdofradio_e2e_t3_composite_sim` (a composite
  TSCC on the simulated Pluto, `--sim-sdr --fpga-chz --fpga-duc --sim-tx`: its transmit IQ decoded by `rdofsdr`, every
  burst on its slot, voice on both slots while lent, P_SYS_Parms with Payload Channel Type 1 only through the lend).
- `--sim-ext PATH`: external MSs (other programs, such as a radio's MS engine built for the host) on the simulated
  air, through a unix socket, beside the N simulated ones (N may be 0). JSON lines in lockstep with the slots: after
  slot k each client gets what every carrier aired (the burst, its data type and CC, the PDU when its CRC passed, the
  CACH before it with AT, TC, LCSS and the short LC fragment) and the AT after it on the TSCC, plus what became of its
  own bursts; it answers with its bursts for coming slots (a PDU, a voice header, terminator or burst, or 33 bytes as
  given), each with a timing error in µs. The site waits up to 2 s for each answer, then drops the client. External
  bursts join the collision count with the simulated MSs'; one on a channel not on air in its slot, or more than half a
  slot off, is lost. `--sim-ext-loss P` and `--sim-ext-err P` lose or corrupt each one at random; `--sim-fast` runs
  the slots as fast as the clients answer. Each inbound burst gets a log line. The format is in
  `sdr/cli/rdofradio_simext.h`.
- Rust in the Linux build: `rust.cmake` has `FEATURES`; `sdr/cli/tools.cmake` builds `rdof_rust` with only the `t3`
  feature (so the C modules stay C) when cargo is found and `RDOF_TIER3` is on, for `RDOF_RUST_TARGET` when cross
  building; the Pluto container installs rustup with `thumbv7neon-unknown-linux-gnueabihf`.
- Provisioning: each `cfg/tg` document's `hang_s` (1-60 s; else the site's) and `priority` (0-3) go to the controller
  (`rdof_t3_tg_policy`, 64 talkgroups): a group call's channel hangs for its talkgroup's time, and a group request's
  priority is the most of its own, the MS's and the talkgroup's. A deleted document's entry goes.
- Neighbors: the unit subscribes `node/+/info` and `node/+/online`. Another node whose `info` has a `trunk` object of
  the same MODEL and NET is an adjacent site (its C_SYScode from its system, `rdof_t3_syscode`, its TSCC channel,
  frequencies and color code, and its `priority`), active while its `online` is `1`; `cfg/node`'s `neighbors`, when
  given, keeps only the sites it lists.
- Tests: `rdof_t3split_tests` (a two-carrier site, carrier B on a fake split TX half: bring-up, UTC alignment,
  a call on carrier B as `TX_SCHED` on the UTC slots followed by a simulated MS from what the half airs, a heard burst
  labeled by slot, unkeyed after the hang); `rdof_t3unit_tests` (two sites over a broker, `cfg/tg` hang, the
  neighbor list; a four-carrier site on the burst path: every payload channel in use, a pre-emption with the RC read
  back from the air, an emergency alarm).
- Carrier timing: both carriers count the host's UTC slots. Carrier B's split half follows the host's clock
  (`rdof_t3split_utc`, measured each minute). Carrier A's modem sits on the same grid through rdofradio's slot timing
  (`sdr/cli/rdofradio_utc.c`): each read of the receive stream stamped with its arrival on the host's clock, the
  sample clock on the earliest arrival of every 2 s and its rate from anchors two minutes apart, the map handed to the
  modem before every pull. The site keys carrier A once the map exists (the modem snaps to the grid at key-up, then
  steers a sample a slot at most), or after 10 s without one, on its own count as before. The host's clock is the
  reference even when nothing disciplines it ("own time": a PlutoSDR runs no NTP client); one site needs its carriers
  on one clock, not on UTC. A step in the host's clock moves both carriers' grids; carrier A steers there at 21 us a
  slot, carrier B jumps at its next measurement.
- Tests: `rdofradio_e2e_t3_car2` (both carriers out of a file device: calls granted on carrier B with air MSs on both
  carriers; rdofsdr decodes the transmit file at both outs: the same slots at the same sample, CC, carrier B's voice,
  equal levels); `rdofradio_e2e_t3_car4` (four carriers out of a file device, twelve air MSs, six calls at once, the
  last on carrier 4; all four outs decoded on carrier 1's slots at equal levels); `test_two_carriers` in
  `rdof_sdrmodem_tests` (the sum within full scale, each carrier 6 dB under one alone, an inbound burst on the same k
  under either modem). An RF inbound burst on carrier B's `in` is checked through that k mapping, not end to end (the
  air MSs' inbound to carrier 2 is).
- Every carrier on a split TX half (a split transmitter setup: two RadioFoundry radios sending the two
  outs, the SDR hearing both ins): the TSCC's out on a radio in the settings makes every carrier's a radio
  (`good-tier3-splits.json`). rdofradio brings each half up on its port as carrier B's above, refuses the TSCC's
  half unless its INFO has `RDOF_OPS_CACH` (the CACH with each `TX_SCHED`: the AT and short LC slot by slot), and
  leaves the SDR's modem unkeyed (no slot source; its receiver is every split's RX half). The main loop's poll pumps
  every split on the UTC slot (`rdof_t3unit_split_pump` each; the controller runs once). A split keys once its
  half is on the UTC grid. The reader threads stamp each read from a port when it comes: the halves' replies
  timed by the poll instead (up to 20 ms late) left the clock sync's bound too wide to align. With `--air-ms` the
  air MSs hear each carrier's slot as its pump sent it (`rdof_t3rf_split_sent`, a ring of 16 slots in the split's
  state), up to the current UTC slot. `rdofradio_e2e_t3_split` (host tests' build only: the port `sim-split*` is a
  simulated half, `host-tests/fake_radio.h`, on a socket pair): two carriers on simulated halves, four air MSs
  registering through carrier 1's half and a call on each carrier, every slot of carrier 1 scheduled with its CACH,
  the SDR's modem sending nothing.
- Every carrier on two radios, no SDR (a split transmitter and split receiver setup): the TSCC's `in` on a
  radio makes every carrier's `in` on its own radio (`good-tier3-radios.json`). rdofradio runs the site on the host's
  monotonic clock (`rdofradio_t3_radios`: no receiver, no `--file`), each carrier's two ports with a reader thread
  each, the RX half's bursts placed as above. `rdofradio_e2e_t3_radios`: one carrier on a simulated TX half and a
  simulated RX half (the air MSs' bursts go to it, reported 8 ms after their slot ends), three air MSs registering,
  a call, a UDT poll and an IP connection advice, run with RX_META and without; every RX-half burst placed by RX_META's slot, or every one by parity.
- Not done: carrier B's split half on air; the all-split site on air and the site on two radios a carrier (the
  radios' CACH op and RX_META are host-tested only on both sides, 2026-11-13); the radios site serves no web page or
  bench port (rdofradio's main loop is the SDR's); three or four carriers on a device (the Pluto's CPU for the extra
  modulators, the outs within 64 kHz of the LO with `--fpga-duc`).

## 10. Network services

In the network services' own repository (with the router, the Python library and the legacy adapter).

- `rfnet` library: the `setup` item in `callmsg`; topic helpers for `cfg`, `ms`, `status`, `cmd`.
- Router: location from `node/+/ms/+` records; `where` gains `source`; early `reject not_found`; `cfg/ms` `enabled:
  false` blocks routing to and from that ID; status counters for setups.
- Manager (`rfn-manager`): reads a provisioning directory (`net.json`, `nodes/*.json`, `tg/*.json`, `ms/*.json` or
  one `provisioning.json`), validates it, publishes the retained `cfg` topics (deleting ones no longer present), bumps
  `rev` on change, watches the directory, serves the REST API (`GET/PUT/DELETE /api/cfg/...`, `POST /api/cmd/{node}`)
  and the dashboard, and keeps an in-memory picture of the network from `node/+/#`, `where/+`, `router/+/#` for the
  dashboard.
- Dashboard: one page, live over Server-Sent Events from the manager: nodes (online, kind, firmware), trunk sites
  (channel grid with each slot's use, queue, counters), registrations (by site, with talkgroups), calls (live and the
  last 200), last heard, router status, and the provisioning documents with an editor that writes through the API.

## 11. MS simulator

`t3ms` (Rust, `no_std`): an MS that knows one site (no hunt) and follows 361-4 for what the site supports:

- waits for C_ALOHA; random access with the Aloha's Backoff and NRand_Wait; retries up to NRand_NR (6);
- registration (and de-registration), with a subscribed talkgroup or a list of up to 7 (`register_list`: the
  upload when the TSCC asks, the Response_Info bits kept);
- DGNA (`send_dgna`): sends a transfer (Address or Mixed Format) to an MS; takes one addressed to it, answers
  MS_Accepted and takes calls to the talkgroups it got;
- group and individual call requests; follows grants to the payload channel; talks for a set time (voice header,
  voice bursts, terminator), P_MAINT DISCON at the end of an individual call; returns on P_CLEAR or TV_Inactive;
- answers C_AHOY: accept, busy, no answer, or FOACSU alerting then answer, as configured; an authentication
  challenge with its key and PSN (`rdof_t3ms_key`), or MSNot_Supported without one (section 3.14);
- the Reverse Channel cease command: finishes its superframe, sends a terminator and stops talking (6.4.15);
- status delivery (`RDOF_T3MS_DO_STATUS`, the status in `talk_ms`): sends one to an MS, a talkgroup or TSI; stores
  the ones delivered to it or its talkgroup and answers an individual one as configured.
- power save (`set_power_save`): asks for it in its registrations, hears the TSCC only in its wake frame and for
  T_Awake (2 s) after a PDU to it; mass re-registration: registers at a random time in the Reg_Window, ignores
  repeats inside it, a Reg_Window 0 cancels; counts the C_BCASTs it hears by type.
- C_MOVE: an idle MS it applies to moves to that channel's LCN 0 (one in its list); a TSCC that said it
  hibernates: no hunting, and BS_Dwn_Act every 600 ms when it has something to do; after 5 with no C_ALOHA back
  (out of range, or gone) it hunts as for any TSCC gone quiet.
- full-duplex calls (`RDOF_T3MS_DO_DUPLEX`): follows a PV_GRANT_DX to it, transmits in offset timing
  (`rdof_t3ms_tx_t.offset`), both parties talk (the called MS 2 s), the caller disconnects; `set_no_duplex` answers
  the radio check C_NACKU(MS_Duplex_Not_Supported). `RDOF_T3MS_F_BROADCAST` makes a group call a broadcast call;
  a BTV_GRANT is followed by the talkgroup's members (any MS for an all-call).
- packet data (`send_data`, `rdof_t3ms_data`): one message (SAP 4, confirmed or not, single or multi-item, rate 1/2
  or with `RDOF_T3MS_F_RATE34` / `RDOF_T3MS_F_RATE1` rate 3/4 or 1) to an MS, a talkgroup or the site; it takes
  messages at any rate addressed to it or its talkgroup (CRCs checked), answers confirmed ones with an ACK, NACK or
  SACK, sends a SACK's blocks again (3.16) and leaves the channel as 6.6.3.3.2.5 says;
- stun, revive and kill: answers C_AHOY from STUNI with Message_Accepted (or MSNot_Supported, `refuse_supp`); with a
  key and `set_stun_auth`, and always for a C_AHOY from KILLI, challenges the site with C_ACKVIT, checks the
  C_ACKD(Authentication_Response) and answers MS_Accepted or Recipient_Refused (a kill without a key:
  MSNot_Supported). Stunned, it makes no requests and answers no checks, grants or downloads; killed, nothing at all;
- ALS (`RDOF_T3MS_F_ALS`): asks for an ALS call and listens; called, answers the ALS radio check Message_Accepted (or
  MSNot_Supported), then transmits on the matching grant for T_ALS (10 s);
- call diversion (`divert`, `divert_clear`): sets one (the address upload), clears its own or the incoming ones;
  takes a diverted address in answer to its request (`diverted`) and ends the request;
- transmit interrupt (`RDOF_T3MS_DO_INTERRUPT`, `interrupt`, `als_end`): interrupts the call it listens to and talks
  on P_PROTECT(EN_PTT_ONE_MS) to it, or ends its ALS call (section 3.20); `rc_deaf` makes it ignore the RC;
- emergency and priority options; cancel.

`t3air`: a slot-exact air between one site controller and N MSs: TSCC outbound to every MS on the TSCC; inbound
collisions (two MSs in one inbound slot: neither is heard, and the site gets `rx_bad`); payload channels with their
members; the Reverse Channel to the MSs on the other slot; optional loss rate and delay. Scenarios script MS actions
by time and check outcomes. The burst-path simulator (`t3sim`) reads the RC out of the aired bursts the same way.
Its MSs' voice is near-silence that never repeats a frame (the silence frame's parameters with a counter in the 8
lowest of the 49 bits, FEC coded again), each burst B-E with the call's LC embedded: a radio may take a frame equal to
the one before for a stale read and drop the call (seen on a radio on the bench, 2026-11-13).

Used by: `cargo test` (scenarios), the C host tests (through the C API), rdofradio `--sim-air`. External MSs join
the same air through `--sim-ext` (section 9.4), so another MS implementation can be checked against the site
and against `t3ms` on one air.

## 12. Tests

| Level | What | Where |
|---|---|---|
| PDU codec | Every PDU the site sends or reads: field packing against the 361-4 tables, round trips, known vectors from a standard site's captures (decoded values, not checks) | Rust unit tests |
| Controller | Scenarios over `t3air`: registration open/listed/denied, collisions and backoff, group call, queue and grant on release, late entry repeats (through the hang time), hang and P_CLEAR, call timer, individual OACSU and FOACSU, no answer, cancel, busy called party, Not_Supported, network group in and out, network setup both ways, Tier II implicit setup, records reload, provisioning changes, link loss, the radio check and selective clear on a voice payload channel (an MS, a talkgroup's colliding answers); short data (`t3sdtests.rs`): UDT MS to MS, MS, talkgroup and site, 1 to 4 blocks, refusals, store while busy and its timeout, cancel, the kept upload slots, CRC errors and a missing upload, status to MS, talkgroup and site, polling, UDT short data polling (the C_AHOY's fields, the polled MS's upload and the download to the caller, its refusal mirrored, not here, itself, a gateway; across two sites: the data back in the result, a refusal, no site with the MS, the application's poll), the site's own sends (a UDT poll from SDMI too), the unsolicited radio check (an MS, a talkgroup, no answer), a full table, the network both ways; packet data (`t3pdtests.rs`): MS to MS unconfirmed and confirmed, rate 3/4 and rate 1 (unconfirmed to an MS and a talkgroup, a damaged block lost; confirmed with a damaged block: SACK, C_RDATA, the F = 0 retry, the ACK; retries to N_RtryLmt; `t3pdrate.rs`: the blocks at each rate, CRC-9 and CRC-32 against the B.3.9 / B.3.10 formulas), the availability check, PD/TD_GRANT single and multi-item, data hang and clearing, to a talkgroup, to the site (TSI, data ID, IPI), the IP address upload to IPI (its C_AHOY, the address taken either way round, the upload refused, off), IP connection advice (added with the power save offset, an address another MS holds, deleted and still registered, one not held, no IP service), refusals (NACKU mirrored, no answer, not here, multi-part, itself, talkgroup not allowed, busy), queued and canceled, the site's own sends; packet data across sites (`t3pdnettests.rs`, two sites; `t3pdnet.rs`): confirmed MS to MS with a damaged block on each air link (SACK at both), unconfirmed at rate 3/4, refusals (not found, no answer, a lost setup, the link down), talkgroup data to the site that carries it, data with no setup checked first, the network form at each rate, the relay's retries and results, a multi-item call (granted single-item at the far site), an ALS call across sites (the setup's flag, table 6.46 there, refusals) and its termination by SD_INTR; talkgroup lists (`t3tgtests.rs`): registration with a list (the
C_AHOY's fields, the Response_Info bits, a talkgroup refused), all accepted, replaced, replaced by a single
subscription, dropped on deregistration, a refused registration; DGNA MS to MS (address mode, a call on the new
talkgroup, alias mode, delete all), refusals (off, talkgroup not allowed, itself, the site, not here, the called MS
refuses), the site's own DGNA; supplementary services (`t3sutests.rs`): stun (the C_AHOY's fields, requests from
and to a stunned MS refused, registration kept) and revive, stun not supported, no answer, kill without a key
refused; stun and revive with authentication (C_ACKVIT, the C_ACKD's fields and response, MS_Accepted), a wrong
response (Recipient_Refused), a lost final answer (the C_ACKD repeated), no key at the site, no response heard;
kill (KILLI, the record removed, no answer after), refused, not supported; DGNA to a stunned MS; an ALS call
(the radio check's fields, the called MS transmits, the caller listens), ALS not supported by the MS, not offered,
the de-key statuses 123 and 125 refused from TSI with transmit interrupt off; call diversion set, used (voice and short data diverted with the
notice's fields, status not), cleared by TSI and DIVERTI, to a talkgroup, the upload's blocks from the Proxy Flag,
refusals (off, PSTNI, itself, a talkgroup not allowed), a UDT poll's Div_Cause_Fail | Rust tests (`cargo test`, run by ctest) |
| Control channel features | Scenarios over `t3air` (`rust/src/t3ctltests.rs`): pre-emption and the RC cease, status delivery and alarms, 3 and 4 carriers, the C_BCASTs, mass re-registration, power save (a call, a status, packet data, short data and a poll to a sleeping MS in its wake frame; the poll's caller told to wait), C_MOVE, the asynchronous TSCC, full-duplex and broadcast calls; through the radio layer and `t3sim`: 4 carriers with pre-emption, a duplex call | Rust tests; C host test `rdof_t3unit_tests` |
| Transmit interrupt | Scenarios over `t3air` (`rust/src/t3intests.rs`): a group call interrupted (the request and its C_ACKD, the RC in the TSCC's slot, the talker ceasing, P_PROTECT's fields and count, the interrupter talking, the others hearing it), the RC on a payload carrier, an individual call interrupted, in hang time, a talker that won't cease, an ALS call ended by its caller, the refusals (not the caller, G/I, no call, not a party, a broadcast call, the talker itself, a second interrupter), off by default, the call timer de-key on and off; P_PROTECT against table 7.31 (`t3spec_pdu.rs`); through the radio layer and `t3sim`: a group call interrupted, the RC and P_PROTECT read back from the air, the interrupter's voice header | Rust tests; C host test `rdof_t3unit_tests` |
| Phone calls | Scenarios over `t3air` (`rust/src/t3phtests.rs`); the SIP user agent, G.711, the vocoder client against a fake vocoder; a site with a SIP server, a far phone and a fake vocoder on the host (section 3.23.9) | Rust tests; `rdofradio_e2e_t3_phone` |
| C API | Init, a short scenario through the FFI, layouts | C host test `rdof_t3_tests` |
| Web view | The C_RAND heard and answered events (order, fields, another system's registration), `radio_view` in a group call; the JSON during a call (radios, states, activity newest first, a small buffer) | Rust tests (`t3tests.rs`); `rdof_t3unit_tests`; `rdof_hostweb_tests` (`/api/trunk`, the cap) |
| Packet data on bursts | MS to MS confirmed data and MS to the site's IP gateway (NAT, the gateway's ACK sent down by the site) over the burst path; across the two sites through the broker: confirmed MS to MS (the setup request with its data flag and the `data_pdu` message checked byte for byte but the stream ID), and the gateway's reply to an MS at the other site | `rdof_t3unit_tests` |
| Radio layer | Burst building (CSBK, MBC, CACH with C_SYS_Parms and AT), parsing back, the slot source in the SDR modem (timing, short LC, AT), payload channel regeneration and P_CLEAR, split output frames | C host tests |
| Settings | the `tier3` app: good and bad files, schema | C host tests, `test_schema.js` |
| Network | `setup` item vectors, Tier II auto-answer, records, `cfg` parsing and precedence, cache | C host tests (`rdof_mqttnet_tests`), Python tests in the network services |
| System | Two `rdofradio --sim-air` sites + router + manager over mosquitto: registration, local and wide-area group calls, a private call across sites, a move from site to site, link loss and recovery | network services' `tests/test_e2e_t3_sim.py` (skipped without mosquitto or rdofradio); in-process: `rdof_t3unit_tests` |
| On air | The SDR site's TSCC decoded by a bench receiver (C_SYS_Parms counter, Aloha, broadcast timing, AT, every CRC); then registration, calls and the services from radios at one and two sites (section 13) | a licensed frequency, low power |

## 13. Support status

### 13.1 History

Built from 2026-11-05 on simulated air (two sites over a broker, external MSs through `--sim-ext`). On 2026-11-12
the site became Rust only: `t3rf`, `t3cfg`, `t3unit`, `t3sim` and `t3split` moved from C to `rust/src` (cargo
feature `tier3`); rdofradio's device, MQTT and socket glue (`rdofradio_t3.c`, `rdofradio_simext.c`) stays C behind
the C headers, and a C-modules build (`RDOF_RUST` off) has no Tier III site. The PlutoSDR bundle carries rdofradio
xz-compressed; a program too big for the flash runs from the SD card's RDOF partition.

First on air on 2026-11-12: the SDR site's TSCC, decoded by a bench receiver; after one fix, 12 minutes and 24,519
bursts with no gap and every FEC and CRC good, never more than two TSCC blocks between Alohas. Radios with RadioFoundry's MS engine followed from 2026-11-13,
then a second site on a stock duplex modem (tier3-hat.md), roaming between the two, and the services in the tables
below, through 2026-11-15. Merged to main on 2026-11-16 (PR #9). The BrandMeister login (5.11) was checked on the
real master on 2026-11-20. Git has the commit-by-commit history.

Bugs the air found, all fixed: the grid moved when the host's clock was stepped after key-up (carrier 1 now keys once
the clock settles); voice with no embedded LC; a talkgroup list's Response_Info with the wrong bits for refused
talkgroups; the site's padding for character formats in UDT short data, and its pad octets sent across sites; an IP
gateway not started at a trunked site, and replies to an MS dropped there; air MSs that didn't read the RC; rate 3/4
blocks from a radio whose trellis encoder doesn't start in state 0 (now decoded from any start state).

An ETSI conformance suite (`rust/src/t3spec_*.rs`, `host-tests/test_t3spec_rf.c`), written from the standards
apart from the code, found seven deviations, all fixed (2026-11-12):
- An MBC last block's CRC had the header's mask 0xAAAA; it takes none (361-1 7.4.0, B.3.12). A standard radio would
  have dropped every Chan_Freq broadcast.
- An MBC could start in the slot before a due C_ALOHA and push it to the fifth slot (3.2).
- The simulated MS ignored the Aloha's Mask and Service Function (6.2.1.1.1, 6.2.1.1.2), made 6 attempts for an
  emergency request instead of NRand_NE (10), and sent P_MAINT to the called MS instead of TSI (table 7.32).
- The settings refused SITE 0, which table 6.5 counts (a Small network's 5-bit SITE gives 32 sites). Nothing used
  0 as "no site" (a peer's info is marked by a nonzero syscode, and PAR is never 0), so 0 is allowed. The standard
  site in the off-air captures sends SITE 0.

### 13.2 Support tables (2026-11-15)

"Sim": the host tests (cargo, the ETSI conformance suite, rdofradio's end-to-end runs). "On air": tested on air
against radios running RadioFoundry's MS engine (commercial portables, a DM-1701, a DM-1801 Pro), and the air MSs (the site's simulated MSs, sent
on air by the SDR). No standard Tier III radio from another maker has been tried: both ends follow our reading of
the standard, so none of this shows a commercial Tier III radio works.

One site (the SDR site, two carriers):

| Feature | Sim | On air |
|---|---|---|
| TSCC: C_SYS_Parms and its counter, C_ALOHA, the C_BCASTs, the CACH | yes | yes: 12 min decoded clean; the radio's counter checked against the short LC |
| Random access: answers within NWait, C_WACKD in a Vote_Now block (3.3, 3.11) | yes | answers mostly 3 frames after the access; one held 14 slots by a Vote_Now block (2026-11-14), the C_WACKD for it not on air yet |
| Registration: by syscode, talkgroup or list; refusals | yes | yes |
| Authentication at registration | yes | yes: the right key accepted, a wrong one denied |
| Group and individual voice, the availability check | yes | yes, on both carriers |
| Broadcast calls and all-calls | yes | yes: cleared right after the terminator |
| Emergency alarm, emergency call, cancel | yes | yes |
| Emergency pre-emption | yes | yes: the second radio (50 mW) talking to TG 1 on site 1 run with one payload channel (no composite TSCC), an air MS's emergency call to TG 2 made from inside that call; the radio ceased on the RC 1.09 s after the request was queued, and the emergency call had TS2 0.2 s later (2026-11-14 22:04 UTC) |
| Status, status polls, UDT short data | yes | yes |
| UDT short data polling | yes | yes: the radio polling an air MS, and an air MS polling the radio, asleep or not (2026-11-14) |
| Packet data at rate 1/2, 3/4 and 1, up to 127 blocks | yes | yes: IP text messages, confirmed and unconfirmed; confirmed from a radio (the DM-1701, RadioFoundry's engine) to an air MS at rate 3/4, 1 and 1/2, each taken whole on its first send (2026-11-15 00:17 UTC); rate 3/4 from an HR_C7000 radio to the IP gateway (991860dd). Trellis start state per radio (`rdofradio -v`, 24fec1b0): the DM-1701 (HR_C6000) starts in state 0, all 10 blocks of a confirmed rate 3/4 packet at metric 0 (2026-11-15 02:30 UTC); the HR_C7000 portable in state 4 or 7 (they send the same first point); the MD-380 (HR_C5000) not yet measured. Long messages (127 blocks) host-tested only |
| IP address upload to IPI, IP connection advice | yes | IP connection advice yes, with and without power save (2026-11-14: the C_AHOY from IPI, the radio's address upload and the C_ACKD within 0.64 s); the upload before a data call to IPI and the datagram through the IP gateway to a host, yes; the host's reply back down: on the Pluto's site with its air MSs (2026-11-14 13:16 UTC: the ACK on the payload channel, the host's pong on a grant of its own, confirmed and unconfirmed); to a real radio (an HR_C7000 portable, 2026-11-14): unconfirmed at 13:26, confirmed rate 1/2 at 15:30 and 15:46 (the ACK, then the pong). Its rate 3/4 blocks failed the CRC-9 (its trellis encoder doesn't start in state 0; the radio now sends confirmed IP at 1/2, and the site decodes such blocks since 991860dd) |
| Stun, revive, mass re-registration | yes | yes (PTT refused while stunned) |
| DGNA, call diversion, ALS | yes | yes (2026-11-14): DGNA of two talkgroups from the site, the radio following calls to both; a call to the radio diverted to an air MS, then the diversion cleared; an ALS call from an air MS, the radio sending for its 30 s |
| C_MOVE | yes | to a channel with no TSCC: the radio moved, hunted and came back (2026-11-14); between two sites' TSCCs, both ways (2026-11-14 15:59 UTC, the SDR site 1 and the modem site 2): on site 2 and registered 0.65 s after the command, back on site 1 1.6 s after it (its first try's answer missed by the radio); with no C_MOVE, site 2 withdrawn: the radio's T_Nosig 5.3 s later, then site 1 from its adjacent list, registered on the first try 1.2 s after that (16:52 UTC) |
| Kill | yes | no: not run on the one radio (it would take it off DMR) |
| UDT polls from the site, the radio check (TSCC and payload), the selective clear | yes | the payload radio check and the selective clear, yes |
| Power save | yes | yes: registration, a status, short data and a poll to the sleeping radio, each within one 1.92 s cycle, the radio's receiver off 55-60% of the time (2026-11-14); a group call, an individual call and a packet data call to a radio whose receiver sleeps (a DM-1801 Pro with RadioFoundry's MS engine, PowerSave_RQ 2, offset 1; 2026-11-15 00:14-00:15 UTC): each request, made just after its frame closed, held to its next frame (540 ms, 1.02 s, 0.90 s), the grant or C_AHOY early in that frame, and each call reached it |
| Full-duplex individual calls | yes (off by default) | no |
| Supplementary user data on voice calls (3.21) | yes | yes: both ways, to an MS and a talkgroup |
| Supplementary user data on packet data, UDT short data and statuses (3.21) | yes | yes, across sites (below; 2026-11-14 19:25 and 20:43 UTC) |
| Transmit interrupt | yes | yes: a second radio (an MS with RadioFoundry's engine, its modem's receive tap read for the dedicated RC) on the modem site, interrupted from site 1 in a TG 1 call; it decoded the RC cease, sent its terminator and stopped 1.2 s after the accept, and the interrupter's call followed on the same channel 0.16 s later (2026-11-14 21:43 UTC) |
| Composite TSCC | yes (group, individual, data, emergency, network calls, a sleeping member; 3.19) | yes, on the Pluto as one carrier (2026-11-14 18:20 UTC, t3-fa58d1a8): the radio's call on the lent TS1 while TS2 carried another; an air MS's call on TS1 during the radio's on TS2; the idle radio camped through a 9 s lend, no hunt; its access held until the Aloha, then granted TS1 again. Across sites (2026-11-14 19:21 UTC, both sites one-carrier composite): with TS2 busy on both sites (a network TG 2 call), the radio's TG 1 call from site 2 and an air MS's TG 1 call back each took the lent TSCC slot on both sites; 66 and 49 bursts, BER 0, none lost |
| Composite late entry (`composite_late_entry`, off by default) | yes (3.19) | yes: air MSs (2026-11-14 23:56 UTC, t3-d050bae9 on the Pluto): an air MS switched off through a TG 1 call's grants and switched on while another call held the lent TS1 followed the P_GRANT there in its hang time to TS2, before the TSCC came back. A radio (2026-11-15 00:06 UTC, the DM-1701 with RadioFoundry's MS engine, TGs 1 and 2): in a TG 2 call on TS2 it ignored TG 1's grant for the lent TS1; back on that slot after TG 2 cleared, it followed the P_GRANT for TG 1 (LCN 0, Late_Entry 1) 0.2 s into TG 1's hang, as did an air MS. A radio switched on during a lend camps only when the TSCC is back (it needs a C_ALOHA) and joins on the TSCC's own Late_Entry grant |
| Three or four SDR carriers | yes | no: the SDR site runs two |

Two sites (the SDR site and the modem site, over mqtt-net):

| Feature | Sim | On air |
|---|---|---|
| Adjacent_Site, Vote_Now, priorities | yes | yes |
| Roaming: a move on priority, re-registration at the new site | yes | yes |
| Group calls, individual calls, short data across sites | yes | yes |
| Packet data across sites | yes | yes: air MSs, and the radio's IP text |
| Composite TSCC on both sites | yes | yes: a group call each way, on the lent TSCC slot at both sites (2026-11-14 19:21 UTC) |
| UDT polls across sites | yes | yes: an air MS on site 1 polling the radio on site 2, and the radio polling it (2026-11-14 19:25 UTC) |
| Transmit interrupt across sites | yes (off by default) | yes: the radio on site 2 interrupting an air MS's TG 1 call from site 1 with a status; the talker de-keyed and ceased at both sites (2026-11-14 20:43 UTC) |
| ALS calls and their termination across sites | yes (off by default) | yes: each way, and the caller's status 123 ending it, from the radio on site 2 and from an air MS on site 1 (2026-11-14 20:53 UTC). A called radio that ceases on the RC (the second radio): its terminator 1.16 s after the accept, the site's "ceased", then P_CLEAR (21:42 UTC); one that can't hear it keeps talking past the P_CLEAR |
| Supplementary user data across sites | yes | yes: on UDT short data, a status, packet data and voice, both ways (2026-11-14 19:25 and 20:43 UTC) |

Hardware setups:

| Setup | Sim | Hardware |
|---|---|---|
| The SDR site | yes | yes |
| A duplex MMDVM modem as a one-carrier site, an SDR receiving (tier3-hat.md) | yes | yes, with limits: the radio decodes 1.4 TSCC blocks a second there (8 on the SDR site) and sends each registration twice |
| A duplex MMDVM modem alone, no SDR (tier3-hat.md 3.7) | yes, end to end | yes: texts, and calls on TS2, to a radio. A composite TSCC's call: simulated only |
| Two split TX halves for the two carriers, the SDR receiving | yes, end to end | no |
| One split TX half and one split RX half, no SDR | yes, end to end | no |
| Standby controller (6.2) | yes: two controllers on a local broker through a crash and a hung broker | no |
| BrandMeister login (5.11) | yes: a fake master, alone and beside mqtt-net | the real master, a simulated radio, no RF (2026-11-20) |

Not built: calls through PABX or dispatcher gateways (dialed digits); IPv6;
across sites, duplex calls; talkgroup data from the IP side
(225.x.y.z) to a talkgroup.

Not planned: dual-slot (HI_RATE) packet data. A grant's HI_RATE 0 is allowed (the grant says what the channel does),
and RadioFoundry's MS can't use it: sending on both slots means keying without a gap to hear the outbound (the CACH,
the AT bits), and an MS that can only answer on one slot gains little from receiving on both. The optional
availability check before a short data download or poll (3.15).

## 14. Open

- Interop with a standard Tier III radio from another maker: none tried yet. Every on-air result above is
  RadioFoundry's site against RadioFoundry's MS engine.
- mqtt-net's keys still use the old name: `info`'s `trunk` object, a path's `"trunk": true`, `status`'s `trunk`.
  They are shared with the network services.
- On the modem site a radio decodes few TSCC blocks and sends each registration twice (13.2).
- Not on air yet: a composite TSCC's call on a duplex modem with no SDR, carrier B on a split radio, the all-split and
  two-radio sites, three or four SDR carriers, kill, full-duplex calls, the standby controller; the MD-380's rate 3/4
  trellis start state.

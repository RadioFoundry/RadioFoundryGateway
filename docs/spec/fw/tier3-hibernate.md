# The hibernating TSCC: limits and trade-offs

A Tier III site can take its control channel (TSCC) off the air when nobody uses it, and key it again when a radio
wakes it or the site has something to send. ETSI TS 102 361-4 calls this the asynchronous TSCC, for shared spectrum.
This page says what the standard asks, what the site does, what it costs, and where it doesn't fit. The controller's
part is in [tier3.md](tier3.md) 3.12; the setting is `services.hibernate_s`.

## 1. What the standard says

- 4.0 d) and 5.3.3: for spectrum shared with independent users, where the site must yield the channel when it carries
  no payload. The site stays unkeyed until a radio activates it with a short burst; the radio then synchronizes to
  the TSCC and makes its random access request. The standard trades control channel capacity for trunking there.
- 6.1.1.2 (Shared Channel Unregulated Structure): radios use the polite (listen before transmit) rules of
  361-1 5.2.1 and may send the BS activation of 361-2 (BS_Dwn_Act). Once active, the TSCC sends Aloha and broadcast
  PDUs. The site runs `T_BS_Inactive` (1-300 s) on its inbound: when it runs out, the site hibernates as 361-1 G.2.1
  says and stops transmitting.
- 6.1.1.2: before it hibernates, the site may send Gen_Site_Params with the Hibernating_Flag set (7.2.40).
- 6.2: when the TSCC is unkeyed, a radio's first random access attempt activates it, and the outbound then regulates
  the rest.

The standard doesn't say:

- how long a radio waits after BS_Dwn_Act before it gives up;
- whether the Hibernating_Flag stops a radio from hunting. 6.3.3.1 c) sends a radio hunting after `T_Nosig`
  (1-15 s) with no TSCC PDU, and doesn't name the flag as an exception. Read literally, every radio leaves a quiet
  TSCC within `T_Nosig`, and the flag does nothing. The site and the MS simulator take the flag as the exception: a
  radio that heard it stays and waits;
- what BS address a TSCC answers to in BS_Dwn_Act. The site takes any.

## 2. What the site does

- `services.hibernate_s` (0, the default, never; 1-300 s) is `T_BS_Inactive`.
- With no good inbound block on the TSCC for that long and nothing under way (no call, no request waiting, nothing to
  send), the TSCC sends Gen_Site_Params with the Hibernating_Flag twice, then goes quiet: no C_ALOHA, no
  C_SYS_Parms in the CACH.
- Any good inbound block wakes it, BS_Dwn_Act included, and so does anything the site has to send: a call from the
  network, a status, a page.
- Asleep, the TSCC's carrier is unkeyed when nothing else uses it, on every front end: an SDR, a split TX half or an
  MMDVM modem (tier3.md 3.12). The exception: an SDR that also sends carriers 2 to 4 keeps carrier 1 keyed (section
  4). A payload call on the carrier's other slot keeps it keyed, with idle bursts on the
  TSCC's slot.
- Unkeyed, the site can't tell which slot an inbound burst came in, so a burst heard then only wakes the TSCC: a
  good CSBK of the site's color code does. The radio sends its request again once it hears the TSCC.
- Awake again, the carrier keys on the site's slot grid. Woken by the site itself, the TSCC sends 6 Alohas (360 ms)
  before anything else, so radios regain sync first; woken by a radio, it needs no lead, as the radio waits for an
  Aloha before its request.
- The TSCC never goes to sleep while its carrier is off the air for another reason (a CW ID, a bench job, a modem set
  up again): its notices would go unheard, and radios would take the quiet for a lost site and hunt. Back on the
  air, it stays awake `hibernate_s` again before the notices.

## 3. Radios

A radio on a hibernating site needs to:

1. remember the Hibernating_Flag, and not hunt while the TSCC is quiet;
2. with something to send, send BS_Dwn_Act on the TSCC's inbound, wait for the Aloha, then make its random access;
3. give up and hunt when the TSCC doesn't come back after a few tries.

| Radio | Support |
|---|---|
| The MS simulator (`rust/src/t3ms.rs`) | all three |
| The RadioFoundry radio firmware | none yet: it hunts after `T_Nosig` (5 s) of a quiet TSCC, and never sends BS_Dwn_Act on a TSCC |
| Other Tier III radios | untested; most systems run a fully regulated TSCC, so don't count on it |

So with `hibernate_s` on, a radio without support loses the site each time it goes quiet, and finds it again only
while something else keeps it awake.

## 4. Costs

- **Setup time.** The first request after the TSCC sleeps waits for the wake: BS_Dwn_Act, the carrier keying, the
  first Alohas, then the request. Not measured on air yet; expect several hundred milliseconds more than on an awake
  TSCC on an SDR. An MMDVM modem places its slots anew at each key-up, up to 2 s more (tier3-hat.md 3.10).
- **Hearing while asleep, on an MMDVM modem.** The site counts on the modem reporting what it hears with its
  transmitter stopped. Not measured yet (tier3-hat.md 2.3); a modem that doesn't would only wake for the site's own
  sends.
- **The CW ID.** On a modem, an ID goes after the site last transmitted, none while it sleeps with nothing sent. Woken,
  the site holds a due ID 10 s, so the waking radio's request is answered first. Each ID keeps the site awake
  `hibernate_s` more, as above.
- **An SDR with several carriers.** Carriers 2 to 4 on the SDR hold their keys and count their slots with carrier 1,
  so carrier 1 stays keyed while the TSCC sleeps: the TSCC goes quiet, but nothing is saved on the air.
- **Nothing broadcast while asleep.** No Aloha, no system parameters, no time, no neighbor list. A radio can't tell
  whether it's in range, and its signal meter has nothing to show.
- **Calls to the site.** The site wakes itself for a call from the network or another radio, so a radio that stayed
  on the TSCC still hears its C_AHOY or grant. A radio that hunted away (no support, or `T_Nosig` taken literally)
  doesn't, and the caller gets MSaway.
- **Power save.** A radio in power save listens only in its frames; the site keys for those it has to reach, as when
  awake.
- **Shared channel.** Radios must listen before they send BS_Dwn_Act or a request, as on a conventional channel.
  Another user on the frequency delays the wake.

## 5. Roaming and several sites

The standard writes the asynchronous TSCC for one site on its own. Between sites it doesn't fit:

- **A sleeping site can't be found.** A hunting radio takes a channel as a TSCC only when it hears a TSCC sync
  (6.3.2.2), and it may not transmit while it hunts (6.3.2.1), so it can't wake a site it is looking for. A radio
  switched on or arriving while the site sleeps finds nothing until something else wakes it.
- **Leaving a sleeping site isn't noticed.** A radio leaves a TSCC on what it hears (bit errors, `T_Nosig`; 6.3.3.1).
  A quiet TSCC gives it nothing to measure, so a radio that drives out of range stays registered there. Calls to it
  go to that site, which wakes and pages a radio that has gone. The radio finds out only when it next wakes the site
  and nothing answers.
- **Site choice.** A sleeping site sends no neighbor list, and radios at other sites can't measure it when they
  choose.

What works:

- **A site on its own** (a hotspot, one site in an area): radios stay on its frequency, wake it when they need it,
  and the site wakes itself for calls to them.
- **Several sites, each area with one always on.** Hunting radios find the awake site; quiet edge sites may sleep,
  with the limits above for radios that roam onto them.

Not built:

- **A beacon.** A sleeping site would wake for a moment every so often (a few Alohas with the flag), so radios could
  measure, choose and find it. Outside the standard, but harmless to a radio that follows it; it keeps most of the
  duty cycle saving.
- **Wake probes.** A hunting radio sending BS_Dwn_Act on each candidate channel would find sleeping sites, but breaks
  6.3.2.1, costs transmissions, and collides on a shared channel.

## 6. Choosing

| Site | `hibernate_s` |
|---|---|
| On its own, with radios that support it | on; 30-120 s keeps the wakes few |
| One of several, radios roaming between them | 0 (off), unless the area keeps another site awake |
| Radios without support | 0 (off) |

A site that sleeps saves its transmitter everything but `hibernate_s` after each burst of use: less heat and power,
and no idle carrier held on a shared frequency.

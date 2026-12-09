# Devices heard: scanning, reports and how they spread

Design and first build, 2026-12-08. This stage is scanning, the reports, spreading them to every button, and a live
table on the page. Not yet: the map, logging to flash, FTM, and anything in the firmware that uses what the others
hear.

## What it's for

- **Locating things on a map, roughly:** iTag trackers (about 20) on players, flags, bosses and props; and every
  other BLE device too (phones, earbuds, watches), since more devices near a button means more players near it, even
  when a phone's address changes every 15 minutes or so and a new one turns up. An icon moving about is still worth
  showing when nobody knows whose it is.
- **What a reading means:** a loud reading only happens close by; a weak one can be far, or close behind a body.
  So one strong reading on another button says a device isn't near this one, and a reading that's a few seconds old
  still says something. Readings are kept, with their age, rather than thrown away.
- **Accurate positions** (exactly between three buttons) are for ESPs ranging with FTM, later. RSSI is for the
  basics.
- **Roles** (a player and their team, a flag, a bomb, a zombie) are a separate layer, set up per game in the page
  later. This stage only says where devices are heard.
- **Every button gets every report,** not just a page: a page could be at any button (or several), and later
  firmware rules will want what the others hear.

## Scanning (src/ble.c)

- **A passive scan on 1M, all the time** (window = interval = 100 ms), while the scan setting is on and the button is
  on or in auto-off (not off, not in deep sleep, not peeking). It has no end of its own; it gives way to the Coded scan
  for buttons (600 ms every 15 s or so, which takes 1M adverts too meanwhile) and to a connect attempt, and starts
  again when they finish. The 5 s scan-chain check starts it again if it isn't running when it should be.
- Coded adverts aren't used for this: their RSSI isn't comparable with 1M's, and buttons on Coded are links already.
  The buttons' own legacy adverts are heard like any device, so button-to-button RSSI on 1M comes along with it.
- **Power:** the radio receives nearly all the time while scanning, so the chip doesn't light-sleep much. Less than
  the LEDs at full brightness, but a game that doesn't need it can turn it off.

## What a button reports (src/scan.c)

- **A slot per device, 0–255, given by the button that hears it.** The slot number stands for the address in that
  button's reports, so an entry is 2 bytes (slot, value) instead of 7. The address goes in a name record (8 bytes)
  in the next two periods after a slot is taken (one may be lost), and after that two names a period round the
  devices heard in the last minute, for anyone who missed them. A page that joins asks the button it's linked to for
  every name it knows (its own, and those it's seen in the others' reports: up to 12 other buttons, about 1.8 KB
  each).
- **Slots are reused** when a device hasn't been heard for a minute (or 15 s if all 256 are busier than that), so
  the rotating addresses of phones don't fill the table.
- **The value is the peak RSSI over the last 3 s** (the least faded reading), as −dBm in 7 bits, with the top bit
  set when the device advertised more than once in the period (an iTag does for a while after its button is
  pressed; phones usually do).
- **Each period (1 s by default) a button sends only what changed:** a device heard for the first time, its value
  moved 3 dB or more, 10 s since it was last sent while still heard, or gone (not heard for 15 s: value 0, once).
  However fast a device advertises, it's one entry a period at most. A period with nothing to say still sends an
  empty item (7 bytes), so the others can tell "nothing changed" from "reports aren't arriving".
- **The kind** (iTag, button, Apple, Samsung, Microsoft, Google, other named) is guessed from the advert: an iTag
  by its name ("iTAG...") or service 0xFFE0, a button by our service UUID, the rest by manufacturer data or Google's
  service UUIDs. Passive scanning gets no scan responses, so a name that's only in a scan response isn't seen: check
  on a real iTag which it is.
- **Items:** `u8 len, u16 origin, u8 seq, u16 time (network ms / 100), u8 names, names, entries` (the exact layout is
  in `design/ble-protocol.md`, "Frames"), 100 bytes at most, so a period with a lot to say is several items, each
  with its own sequence number. The sequence numbers start at a random value after a restart.

## Spreading (src/mesh.c)

Reports aren't events: they aren't logged, they aren't sent again, and a page gets them only live.

- **A ring in RAM** (96 items) holds what this button made or took in. Each link has a cursor in it and sends
  what's there, a few frames per connection interval, skipping: the link an item came from, items from the peer
  itself, origins the peer has muted, and anything more than 8 s old (a backlog after a slow spell, not worth the
  airtime).
- **One link per origin:** a button takes an origin's reports from whichever link brings a new one first. If
  another link brings it one it already has, it tells that link "mute this origin" for 30 s; when the 30 s run out
  that link sends one again, and if it's still a copy it's muted again. So a button gets each report about once,
  however many links it has, and every few tens of seconds one copy per extra link is the cost of finding out
  whether the way has changed.
- **Fast recovery:** if the link an origin's reports came on drops, the button unmutes every other link for that
  origin at once. If the reports stop coming without a drop (the link it came on lost its own way to the origin),
  it unmutes them after 3 s, or three of that origin's usual gaps if longer.
- **Pages** get every item on their active link (none on a passive one), and send nothing back but the names
  request.
- **Why not every report over every link:** that's every report once per link, which grows with the number of
  links. This way each button receives each report once, and on average sends each once, so it grows with the
  number of buttons reporting and what they hear, not with how well connected the network is. A button that
  doesn't report (or a phone-less relay in the middle) only passes things on.

## How much traffic

A rough guide, to be measured: 50 people with a few devices each, about 150 devices; a reporting button that hears
most of them might send 50–60 changes a period, about 130 B/s with the names. Ten reporting buttons is then about
1.3 KB/s that every button has to receive once, and on average send once: on Coded S8 (64 µs a byte) about 85 ms
a second each way, nearly 20 % of each button's radio, which is time the scanner doesn't get. A button that passes
reports on to several others whose only way in is through it sends more. The levers are the report period, which
buttons report (a setting each: a button can scan without reporting), and later moving button links to S2 or 1M
(a quarter or an eighth of the airtime).

## Settings

Per button (config version 6, bytes 46–47): scan for devices (on), send them to the network (on), and how often (1 s;
0.1–10 s). Scanning without sending is for later, when there's a flash log.

## The page

"Devices heard" in the game panel: one row per address, with each button that hears it, strongest first: its value
in dBm, × for more than one advert a period, and how long ago when that's more than a few seconds. Filter by kind,
and "Show gone" for devices no button has heard for a minute. Rows come from the reports on the active link; a slot
the page has no name for shows as `origin#slot` until the names arrive. The demo has iTags, phones (whose addresses
change every few minutes) and the five buttons, walking about a 100 m field.

## To rebuild: freshness (noted 2026-12-09)

Reports send a device's value only when it moves 3 dB or more, or every 10 s, so an unchanged value can't be told
from a missed one for up to 10 s, and "gone" (sent once, in a lossy report) is what says it's not heard. That isn't
what was asked for: a value resent whenever the device is heard again. It makes everything slower and more often
stale than hoped, and may be part of why sudden changes place badly. To be rebuilt that way, weighing the data
size against real logs once there are some. It's a different kind of data to consume, so it comes before much
more work on placing devices on the map (and makes the iTags' slow advert rate not worth working round for now).

On the map, later: a tracker as a single dot with a line towards each node that heard it, opaque near the dot and
fading towards the node (so nodes aren't swamped by lines converging on them, while many lines on a tracker show
that many nodes heard it), weighted by how much that sighting counts.

## Next: the Trackers section (as specified 2026-12-09; not built)

"Devices heard" becomes "Trackers".

- **A choice of tracker type:** tags, phones, etc.
- **Two lists:** enrolled, and seen but not enrolled; a filter shows or hides gone ones (not seen recently). Enrol /
  unenrol buttons move them between the lists.
- **A table:** nodes in columns, trackers in rows, each cell the RSSI and age; a merged row per tracker for its name,
  MAC and actions. Fixed height per tracker row, so it doesn't jump about as values change.
- **Actions, per tracker:**
  - **Link** (if seen in the next minute): connect and stay connected. If it has a link-loss service, set it to
    alert on link loss. (The iTags we have always beep for about 30 s on link loss, softly, and have no link-loss
    setting; the UI should still plan for tags that do.)
  - When linked: **Unlink** (only with a link-loss setting: turn it off, then disconnect quietly) and **Break**
    (either way: disconnect with the link-loss alert, turning it on first if there's a setting).
  - **Beep** (if seen in the next 10 minutes): connect, Immediate Alert (0x1802, louder than the link-loss beep),
    then break. Works for an enrolled tracker no node hears right now: it's done as soon as one does.
  - After a successful beep or break in the last hour, the button becomes **Reset**, which clears that.
- **Beep all:** every node beeps every enrolled tracker it hears, for a limited time (about 10 minutes), skipping
  those already beeped or broken (their Reset buttons show which haven't yet). **Reset all** re-includes them.
  Hearing a tracker advertise every 100 ms afterwards only says it got the command, not that it's collected.
- **Collecting at the end of a game:** link every tag at the setup area; while they stay there they don't beep, and
  one somebody walks off with beeps on link loss as a reminder. Beep the ones still missing. Once all are in, break
  every link and switch the tags off by hand. This needs many connections at once: the C6 allows up to 70 (NimBLE
  is set to 9 now); whether many links mid-game crowd out other connections and scanning is still to check.
- **Battery** can be read over a connection, but any connection ends in a link-loss beep on these tags.
- **Names (labels for trackers that look alike)** are kept on the nodes as configuration that spreads through the
  network (newest by network time wins when nodes resync, checked when a node joins), not only as timeline events:
  the event ring wraps and loses them, and only a page remembers long. (A node's own place and FTM offset are
  different: a page anywhere sets them over the network, but only that button stores them, in its NVS, and the
  others hear them as its events; they aren't copies kept on every node.)
- **Phones by IRK:** later (`design/plans.md`).

## Later

- **The map:** built, in `design/map.md`.
- **Logging to flash:** built, in `design/logging.md`.
- **FTM** from ESPs on flags, bosses, chests and bombs (the C6's FTM errata don't apply from v0.2), reported the same
  way.
- **Firmware use** of the others' reports (near/far, a device near a button that's known to be far away isn't near
  this one), when a game rule needs it.

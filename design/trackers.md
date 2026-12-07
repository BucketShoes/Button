# Trackers, ranging and the map: plan

Started 2026-12-06. Mostly speculative: what gets built depends on the experiments below, and on ideas from the other
admins for how to use it in game. The pieces are split so each can be built and judged on its own, with what each
one needs from the others stated in its section.

Work happens on the `trackers` branch. Anything for the published page has to reach `main` before GitHub Pages
serves it, but the page can be tried from the branch by serving `docs/` on localhost (Chrome allows Web Bluetooth on
`http://localhost`). GitHub Pages can also be set to deploy another branch (Settings, Pages, Source).

## Principles (decided)

- **Never lock out wrongly.** The current props (coloured scrunchies on a pole) have no logic at all, and this has
  to be strictly better. Blocking something players should have been allowed to do is much worse than allowing
  something nobody tries: you can't score what they were stopped from doing, while a wrong score can be eyeballed
  and fixed. Ambiguity gets the benefit of the doubt. For example, a contested point won't be moved by anyone, but an
  uncontested point with people standing outside the circle mustn't be blocked.
- **Shadow first.** Every rule runs as logging only before it can affect play: the button records what it would
  have decided. Shadow results are already useful on their own, for post-game scores and analysis.
- **Scans may fail quietly; the lights may not.** Missing a tracker is fine. The LEDs stay on long because a dark
  button can make the game unplayable (nobody knows what needs capturing), so scanning can idle down where lights
  can't.
- **Setup tiers, as everywhere:** common modes work with no setup, better with minimal setup, and more setup only
  customises.
- **Every ESP joins the mesh** if it can. Things differ by role, not by whether they're a "button". The exception is
  an ESP whose radio is busy all the time with something else: it joins through a sidecar link (below).
- **Roles aren't fixed by hardware.** Two buttons hidden in a chest might be stolen, carried back, mounted at a
  location, pressed together at each capture point, then defended to keep the boss away. So game logic asks "where
  am I, what am I near", and the ranging underneath works whichever way round it has to.
- **No location prompt unless asked.** The page asks for geolocation only when the user presses something that
  needs it (such as "I put this button here"), never on first visit.
- **Power isn't the constraint.** Continuous receive draws less than the LEDs at full, and the battery lasts hours
  longer than a game. Transmit at full power costs more, but the same applies.

## The pieces and what each needs

| Piece | Needs | Gives |
|---|---|---|
| 1. Range test of the buttons | – | confidence in the first RF PCB; the RSSI scale everything else uses |
| 2. Shared firmware, board profiles, roles | – | one firmware on buttons, C6 devkits, GPS C6s, sidecars |
| 3. Radio manager | 2 | time for scanning and ranging, decided by what the game needs now |
| 4. BLE tracker scanning | 1, 3 (a fixed duty is enough to start) | sightings |
| 5. Sighting log and download | 4 | data for everything after it |
| 6. Post-game views: timelines, heatmap, tags not returned | 5 | the first use; shadow scores |
| 7. Identity: enrolment, teams, phones | 4 | who a sighting is |
| 8. FTM ranging service | 2, 3 | distances in metres between ESPs |
| 9. Positions and the map | 8 or GPS; 5 | where things are |
| 10. Shadow rules and scores | 6, 7 (and 8 where a rule uses distance) | rules judged against real games |
| 11. Live rules | 10 | game effects, per-button settings |

**First to try (2026-12-07):**
1. **Tracker advert logging** (4, 5), to analyse after the next game.
2. **An FTM test:** how well it works, with distances shown on screen (8, X4, X5).
3. **How practical brief FTM is while BLE scanning** (X4 with X6).
4. **Towards chest location tracking:** points by distance (11).

The range test (1) runs alongside: the logs and FTM give much of its data anyway. 7 and 8 are independent of each
other; 9–11 follow.

## 1. Range test of the buttons

No real range testing has been done yet. Before anything depends on RSSI:
- button to button: the Coded link's range and RSSI against distance, at a few TX powers;
- a phone on the page: legacy and Coded range;
- legacy 1M adverts: RSSI against distance in the open (the scale for tracker scanning), and with a body between.

The page already shows links; this needs a per-link RSSI readout and a way to log it with the distance.

## 2. Shared firmware, board profiles and roles

One firmware, with a **board profile** for what's fitted (button hardware, bare C6 devkit, Seeed C6, a GPS C6,
servos or sensors) and a **role** set at run time (capture point, carried flag, boss, chest, resource, sidecar).
Simple test firmware is still fine for an experiment that doesn't need the network, but anything that does
(several ESPs locating a tracker between them, or checking that spare airtime is the right kind for scans) runs
in the shared firmware.

- **Buttons are the practical test hardware:** an easy battery setup, stable, and they can be flashed back. The
  Seeed boards are small for heat dissipation. Bare devkits are fine on the bench or with things added.
- **Sidecar:** an ESP whose radio is busy (for example an FTM responder all the time, or one doing something else
  at full duty) talks to a nearby mesh member (its mothership) over UART, or with a little of its radio time, and
  appears in the mesh through it.
- **Two ESPs in one prop** is fine: for example one in a chest for BLE, one for FTM.
- **Custom hardware** (servos, sensors, contacts) can hang off a button or off a non-button ESP.

## 3. Radio manager

One place that decides how the radio's time is spent, by what matters now, instead of each feature taking a fixed
share. What it weighs:

- **Link interval:** faster where it matters (in a line, especially to line neighbours), slow otherwise.
- **Range:** Coded S=8, S=2, 1M or 2M per link, and TX power (see *A quieter network* in `plans.md`).
- **Connectedness:** how many links, how lonely this node is.
- **Tracker scanning:** on or off by game mode, and its duty.
  - **Idle down:** if nothing has been seen for a while, assume it's between rounds and scan less; the first
    sighting brings it back up.
- **FTM windows (piece 8):** continuous for a chest in a tug of war; spread out at setup for the map; once per round
  for static positions.
- **Wi-Fi state:** off; initialised in STA with no connection; SoftAP up as a responder. Which nodes take the
  responder role, and when, comes from here (taking turns, or only some).

Now (2026-12-06) only the Coded scan exists (600 ms every 15 s, about 4 %); legacy scanning isn't built. The airtime
estimate leaves about 90 % of the radio free.

**Radio sharing, from experience on the C6:**
- BLE with Wi-Fi STA or AP coexists well: slightly higher losses, nothing noticeable otherwise. FTM and ESP-NOW
  alongside BLE are less smooth but usable. So it's mostly managing radio time and setting priorities.
- STA and AP are locked to the same channel.
- BLE with 802.11mc FTM hasn't been tried yet (X4).

**Option: ESP-NOW instead of BLE between ESPs.** Only worth it because it's in the Wi-Fi stack that would be running
anyway for FTM, and plays well with it: broadcasts fit the way the event sync already sends everything to everyone
(one transmission instead of one per link), and they give the BLE time back. Against it:
- **Range:** worse than BLE Coded S=8 by a noticeable margin, even with Espressif's long-range (LR) mode, which works
  on the C6. Retransmits help. At about 90 % packet loss the absolute edge is similar (BLE can't get enough through
  to keep or remake a connection, ESP-NOW still gets the odd packet through), but at about 30 % loss BLE wins. BLE is
  probably more than the current field needs, though, especially over several hops or with more TX power (10 dB or
  more of headroom, untested on this PCB).
- **LR hides the AP from phones:** with LR in an AP's protocol list, phones can't see it. Hidden doesn't matter
  here; a C6 sees it if its scanner has LR enabled.
- The page still needs BLE, so phone links and legacy adverts stay on at least some nodes.

Likely keep BLE, unless it interferes with FTM (X4). (802.15.4 has much better range than ESP-NOW, broadcasts, and
needs no connections: 1 km ground to ground at 1.5 m height and +20 dBm, 95 % packet loss, has worked. But it's
harder on coexistence.)

## 4. BLE tracker scanning

- A passive legacy scan on 1M, in the time the radio manager gives it.
- For each node and each frame (piece 5): heard or not, the peak RSSI (the least faded reading; single readings
  mean little), and whether it was heard once or more.
- Stable addresses (public, static random) are tracked one by one. Phones' resolvable private addresses are
  tracked only within one address period (below).
- **Tag addresses are assumed fixed:** the last 4 digits of two tags didn't change over 3 hours. If they ever do,
  the fallback is the advertised name: the adverts have no encrypted blocks, so name and address are all there is to
  tell tags apart.
- **One scan call covers all three channels:** the host gives a scan interval, window and duration; the controller
  opens a window each interval and moves to the next channel each window (37, 38, 39, 37...). Standard HCI has no
  channel parameter. So the tracker scan is one long call with a short interval (tens of ms). (The Coded scan now
  has interval = window = duration = 600 ms, one window per call, so each call is on one channel; harmless, since
  every advertiser sends on all three.)
- **Tracker scanning isn't the same as legacy scanning:** the mesh may later use legacy adverts too (to cut Coded
  scan time), so a legacy scan doesn't always mean a tracker scan. Tracker scanning is what gets logged.
- Buttons and admins' phones are tracked too, not excluded, even when tracking is limited to specific devices.

**Trackers (iTags) as tested (2026-12-07):**
- **Advert interval:** 3500–3505 ms when untouched for days (very steady; the 0–5 ms is the spec's random advDelay,
  0–10 ms per event). A single tap, or just connecting, brings it to 400 ms; setting the immediate alert brought one
  to 100 ms. The faster rate lasts about 10 minutes, then drops back to 3500 ms: too short for a round, unless
  players tap them mid-round. Each also flashed for a while after.
- **Not staggered across channels:** a legacy advertising event sends the same PDU on 37, 38 and 39 back to back
  (under 10 ms apart), once per interval. Whichever channel a scan window is on, the burst passes through it, so a
  continuous scan still catches nearly every event, and several ESPs hear the same event
  at about the same moment: a snapshot from each position, but no extra samples in time. So there's nothing to gain
  from logging the channel (the standard HCI advert report doesn't give it anyway).
- **So an idle tag is one sample per 3.5 s,** and a missed event or two is 7–10 s. Fine for post-game analysis and
  slow rules (presence over tens of seconds), not for fast contests or waiting for several samples. Anything fast
  needs an ESP as the tracker: a C6 can advertise at 20–100 ms, or be ranged by FTM.
- **TX power:** about 10 dB below the buttons in the same box (so about 0 dBm); −15 dBm at best, held at exactly the
  right spot by a phone's antenna. Tapping and connecting didn't change the RSSI.
- **Services:** Battery (0x180F: 0x2A19), Tx Power (0x1804: 0x2A07, which only reports the level), Immediate Alert
  (0x1802: 0x2A06, write and write without response), and 0xFFE0 with 0xFFE1 (notify and read; on iTags usually
  the tag's button press). Each has a read/write 0x0229 reading 00-00, most likely the Client Characteristic
  Configuration descriptor (0x2902) shown byte-swapped, so not a control. No Link Loss service (0x1803).
- **Disconnect alarm:** the tag always alarms on disconnect: slow beeping that stops after about 30 s untouched, or
  at a press of its button. (The immediate alert beeps fast, at both mild and high.) Setting the immediate alert off
  then disconnecting still alarms. With no Link Loss service, it's hard-coded: no known way to turn it off or to set
  the interval.
- **So:** trackers are scan only (adverts). As an option, a button can start a persistent beep on purpose: connect,
  then disconnect when it should beep (finding lost tags, the screaming relic), or stay connected for as long as it
  shouldn't (a connection slot each).
- **Active scanning** (a `SCAN_REQ` answered by a `SCAN_RSP`) is the only way a tag could know it's being looked
  for without a connection. No way to do it was found, and it's unlikely to speed the tag up anyway: dropped.

## 5. Sighting log and download

- A ring in a flash partition, overwritten oldest first, read by the page after the game.
- **Only while tracker scanning, which for now is while switched on or in auto-off** (auto-off is an on mode with
  the displays off). Switched off means no scanning, so nothing to log; a button on a shelf adds nothing. Later,
  scanning may follow the game mode.
- **How long it must hold:** games run about 7 pm until 10 pm sharp (the stadium lights go off), so with setup
  about 4 h a game. Size the partition to wrap only every several hours (say 8 h), as partitions are sized anyway.
- **Frame rate:** 1000 ms for now, tweaked as needed. No lowering it under load yet.
- **Size plan:** start large (about 1.5 MB), for the best debugging data; after testing, shrink to what post-game
  analysis needs (perhaps 512 KB).

**Format: a packed bitstream of fixed-rate frames, sighted or not** (rather than logging changes: RSSI changes by a
few dB almost all the time, and the count wouldn't match between windows). Packed, not byte-aligned: with 4 nodes
heard rarely, most frames are 5 bits.
- **The node set:** the nodes recently seen, in order. A frame starts with a bitfield, one bit per node in the set
  (heard this frame or not), plus one bit for "nodes are being added".
- **Adding:** if that bit is set, an add-node payload follows, describing the new node(s) (address, address type,
  advert type, manufacturer company id: enough to tell tags, buttons, phones and watches apart afterwards). They
  count as heard in this frame, and the bitfield grows by them from the next frame.
- **Then one byte per node heard:** 1 bit for once or more than once, 7 bits for the peak RSSI (as −dBm).
  RSSI 0 means remove this node from the set for the following frames (the bitfield shrinks). Removal only
  after not hearing a node for a while, since add, remove, add, remove costs more than a "not heard" bit each frame.
- **Scan fraction:** what's seen depends on how much of the time was spent scanning, so every so many frames, 7 bits
  give the fraction of time spent scanning since the last one, on a 0–100 % scale. 127 would be all ones, so a
  written value always has a zero bit and can't be mistaken for erased flash.
  - **How often:** a 4-bit field in the sector header, as a power of 2: 0 every frame, 8 every 256 frames, up to 11;
    12–14 reserved (perhaps something variable); 15 never (only in sector headers). The fraction may stay steady,
    or be intermittent once FTM takes radio time, so 256 frames may not suit.
- **Sectors:** every 4 KB sector starts with a header: timestamp (network time and local uptime), frame rate,
  scan fraction period, the current node set, the scan fraction of the previous sector's last part (frames are
  variable-sized, so the scan-fraction marks don't line up with sectors, and the last chunk of a sector would
  otherwise have none), and so on.
  A resume after a reboot or a change of format, frame rate or mode starts a fresh sector, never appending to a tail.
- **Erased tail reads as "not heard":** the erased flash is all ones, so the bits are stored inverted (0 = heard,
  0 = adding), and an unwritten tail decodes as frames with nothing heard. The next sector's timestamp says where to
  cut the previous sector's log.
- **Size:** with 25 nodes in the set and 1 s frames, about 3 nodes heard a frame (tags at 3500 ms): 26 bits of
  bitfield plus 24 of sightings is about 6.3 B/s, plus about 0.4 B/s of sector headers (a node set of about 250 B
  per 4 KB sector). About 6.7 B/s: 512 KB holds about 21 h. For 8 h, 512 KB allows about 18 B/s, so roughly 2–3
  frames a second with 25 nodes. The scan fraction is negligible. Once the frame is longer than the advert
  intervals, slower frames save more.
- **Unfiltered** (every device heard, dozens of phones and watches) is much bigger, but should still last several
  hours.
- **Flash wear:** a ring erases each sector once per wrap. Sized to wrap only every few hours, 100k erase cycles is
  decades; wear is never the limit.
- **Where the flash comes from:** see *Flash budget* below.
- Summaries (near and far counts per team, below) go over the network in the slow tier; raw sightings don't.
- Device lists on request from one admin go back to that admin only, never flooded.

**As built (2026-12-07, `trackers` branch):**
- **Scan:** `ble.c` runs a passive 1M scan (interval 100 ms, window 90 ms, no duplicate filtering, until cancelled)
  whenever the button is on or in auto-off with the radio up. NimBLE runs one scan at a time and, as configured, none
  while it initiates a connection, so it stops for each Coded scan for buttons and for an outgoing connect after one;
  the 5 s scan chain check restarts it if it's ever left stopped.
- **Log:** `src/track.c`, its own task, in the format below.
- **Page, download and host test** (built ahead of the plan; under review): `docs/trackers.js`, characteristic 11,
  `tools/track_test/`.

### Sighting log format (as built; format 1)

Little-endian throughout; bitstream fields MSB first. Code: `src/track.h` (writer), `docs/trackers.js` (reader).

**Partition:** "trackers" (data, subtype 0x42), a ring of 4096-byte sectors. Sector sequence `q` (from 1) lives in
sector `(q - 1) % n`; the oldest is erased and reused when the newest fills. A sector whose header doesn't check out
(magic, sequence matching its place) is skipped.

**Sector header** (byte-aligned, written once when the sector is opened):

| Offset | Type | Field |
|---|---|---|
| 0 | u32 | magic `"TRK1"` (0x314B5254) |
| 4 | u32 | sequence |
| 8 | i64 | network ms at the start of its first frame |
| 16 | i64 | local uptime ms at the start of its first frame (`esp_timer`; frames are timed by this) |
| 24 | u16 | frame length, ms (1000) |
| 26 | u8 | format (1) |
| 27 | u8 | bits 0-3: scan fraction period n (every 2^n frames, n = 0-11; 12-14 reserved; 15: in headers only); bit 4: continues the previous sector's run |
| 28 | u8 | scan fraction of the previous sector's frames after its last scan fraction (0-100; 0xFF none) |
| 29 | u8 | reserved |
| 30 | u16 | tracker scan interval, ms |
| 32 | u16 | tracker scan window, ms |
| 34 | u16 | nodes in the set |
| 36 | u16 | header length: where the bitstream starts |
| 38 | u16 | this button's node id (0 if the radio wasn't up yet) |
| 40 | node × count | the node set at the first frame, in set order |

**Node** (in the header as bytes; in an add payload as the same bytes in the bitstream), 14-22 bytes:

| Offset | Type | Field |
|---|---|---|
| 0 | 6 bytes | address, as on air (least significant byte first) |
| 6 | u8 | address type, as the controller reports it: 0 public (a fixed, registered address), 1 random (static or private; phones rotate private ones), 2 and 3 the same after the controller resolved a private address (not used here). 0xFF never |
| 7 | u8 | advert properties from the report: connectable 1, scannable 2, directed 4, scan response 8, legacy 16 |
| 8 | u16 | company id of the first manufacturer-specific data (0xFFFF none) |
| 10 | u16 | first 16-bit service UUID, listed or from service data (0 none) |
| 12 | u8 | flags: bit 0, a button (it lists our 128-bit service UUID) |
| 13 | u8 | name length, 0-8 (trailing spaces dropped) |
| 14 | name length bytes | the name, if the advert had one |

**Bitstream:** frames one after another from the header's end, each 1000 ms of local time, with a scan fraction
after every 2^n'th frame of the sector:
- **Frame:**
  1. one bit per node in the set, in set order: **0 heard, 1 not heard**;
  2. one bit: **0 adding, 1 not adding**;
  3. if adding: 5 bits, the count minus 1; then for each new node, the node bytes above and its sighting byte (it was
     heard in this frame). New nodes join the end of the set from the next frame;
  4. one sighting byte for each node whose bit was 0, in set order.
- **Sighting byte:** bit 7, heard more than once in the frame; bits 0-6, the peak RSSI as -dBm, 1-126 (127 reserved).
  **0: the node leaves the set** after this frame (not heard; written instead of a sighting).
- **Scan fraction:** 7 bits, 0-100: the share of the time since the previous one (or the sector's start) that the
  tracker scan was running, times window/interval. 127 is never written.

**Erased flash** therefore reads as frames with nothing heard, nothing added and nothing removed, and a scan
fraction of 127 (not written): an unwritten tail never changes the node set. **Where a sector's frames end** is the
next sector's start; the open sector's, what had been written when it was read.

**Writing:** as each frame closes, its whole bytes are written; each byte is written once. The last 0-7 bits wait
in RAM for the next frame, and are padded with ones and written when the sector or the run ends, so a reboot loses
at most those bits. A run (logging switched on) starts a fresh sector, never appending to an old one.

**Open, for you to decide** (choices made while building, not from the plan):
- **Node set:** at most 100 (the RAM table, and the header: 100 nodes with no name is 1400 of the sector's 4096
  bytes); at most 16 added per frame.
- **Leaving the set:** after 8 + 8 × (node bytes) unheard frames (120 with no name), and after 20 when over 80 are in
  the set. The second rule wasn't asked for.
- **A network time jump of over 500 ms starts a new sector** (same run). Frames are timed by local time anyway.
- **Cutting a sector** uses local time within a run but network time across runs, because uptime restarts at a
  reboot and the header has no boot count.
- **A reserved value** (address type 0xFF, a sighting of 127) makes the reader stop reading that sector.

## 6. Post-game views

The first use, needing only pieces 4 and 5:
- RSSI against time for each tag, one row per button that heard it;
- a heatmap: how long each tag (or each team) was near each button;
- **tags not returned:** each tag's last sighting and where, so they all come back after the game;
- shadow scores (piece 10) once there are rules to score.

## 7. Identity: enrolment, teams, phones

- **No setup:** any stable-address tag is "unassigned" and still counts. Lists made once in advance still count as no
  setup on the night: the addresses of the tags (handing out existing tags is no setup), the buttons, and any phone
  that has connected on the page.
- **Minimal setup: teams by respawn.** Hand out tags at the respawns. A tag whose strongest sighting at game start
  is a respawn button joins that team. Later dwell at a respawn may confirm a team but never flips it, because
  fighting near the enemy respawn looks the same as respawning there.
- **More setup: enrolment.** Hold a tag against a button; the page takes the strongest new address and gives it a
  role (player, flag, resource, boss, admin) and a label. Enrolment maps a tag to a small index, so byte k of a
  compact RSSI list is tag k.
- **Admin tags:** the only way a button can know an admin is near without the page.
- **Phones through the page:** a phone connected to a button can say who it is (name, team). The button then knows
  that phone's current address, so its own adverts afterwards work like a tracker until the address rotates. A later
  connection can label earlier sightings of the same address (back-correlating). Disconnecting means more scan time,
  hearing that phone and others at once.

**Phone background:**
- Phones use resolvable private addresses that rotate about every 15 minutes (iOS and Android both default to
  around that). They don't rotate on every advert, so "seen at respawn, then minutes later at an objective" can
  often link within one address period, but it breaks at each rotation.
- Phones mostly don't advertise when idle. What you hear: iPhones' Apple Continuity and Find My frames (whose
  payloads also rotate), watches, earbuds, fitness bands, and Android only when an app or feature advertises.
- Device names are almost never in adverts (they're in the classic inquiry, or the GATT name, which needs a
  connection).
- A player with a phone and a tag counts twice unless the phone said who it is.

## 8. FTM ranging service

**How 802.11mc FTM works:** the initiator asks; the responder sends a burst of FTM frames, each one carrying the
departure time of the previous frame (t1) and the arrival time of its acknowledgement (t4). The initiator stamps the
arrival of each frame (t2) and the departure of its acknowledgement (t3), and computes the round trip
(t4 − t1) − (t3 − t2). So **only the initiator learns the distance;** the responder never sees t2 and t3, and 11mc
has no report back (802.11az adds one, not on the ESP). Results the other end needs go over the mesh.

**What it needs (ESP-IDF, to confirm in X4):**
- Responder: a SoftAP with the FTM responder flag set, on a known channel (its SSID can be hidden).
- Initiator: Wi-Fi started in STA mode. No association: `esp_wifi_ftm_initiate_session()` takes the responder's MAC
  and channel. IDF's example scans first only to find those; if the mesh carries them (the AP interface's MAC, and
  the channel), a blind attempt without a scan should work. If the STA were associated to an AP, the session would
  have to be on that AP's channel.
- So a cycle can be: STA idle (initialised, not connected), FTM session, back to idle; or Wi-Fi fully off between.
  The costs of each step are experiment X4.

**Known figures:** precision is usually about 10 cm, with a fixed offset of a few metres per pair, which calibration
removes. A phone as initiator ranged an ESP responder at 160 m (barely, held up high) to within 5 m. ESP to ESP at
20 dBm may do better, although without a phone's antenna diversity.

**Direction:** both, flipping regularly, so generic logic doesn't have to choose; game logic just asks what's near.
Static or mobile can be a setting, but both still range both ways. If one node really needs to know everyone's
distance itself, the others become its responders for a while. Hopefully flipping is fast enough that this rarely
matters (X4 says).

**Calibration:** a known distance (two ESPs side by side, or at a measured spacing) gives each pair's offset, kept
in config.

## 9. Positions and the map

- **Anchors, best first:** an ESP with GPS (placed, or walked around); "I put this button here" pressed on the
  page next to the button (geolocation asked only then); RSSI from phones is weak evidence at best, since admins
  avoid standing in the middle of important areas.
- **Geometry from FTM:** a walk-around with a GPS ESP, or ranging between the fixed ESPs, solved by least squares
  and pinned to the anchors.
- **What it affects:** mostly the map shown. A misshapen map still knows close and far from everything else, which
  is all capture and scoring need.
- **Display:** button positions, links, tags near each, and the heatmap over them. Map tiles only if the phone has
  data; a plain plot otherwise.

## 10. Shadow rules and scores

Each rule logs what it would have decided, next to what happened (presses, captures, the GMs' calls at whistles).
Rules are turned live only once the logs show they don't block legitimate play. Scores can come straight from
shadow mode: points for time near a point, numbers near a point, chest position.

## 11. Live rules (ideas; each a per-button setting, off by default)

Trackers only choose between outcomes taps could already produce; they never block, except where ranging is
reliable (FTM to a known prop).

- **Capture from undecided:** the team is decided by the time the hold starts, from the strongest nearby player
  tag. The colour shown while held is the colour it will be; release and press again always gives the other colour.
  Any redecision happens only while not pressed and not recently pressed (back to undecided after a while, or
  redecided when other players come close). Tap codes still choose a team explicitly.
- **"Light on" instead of a circle of cones:** "inside the circle" becomes "the light is on", and players get
  closer to keep it on. This turns a silent false negative into one players can see and fix.
- **Forge a path:** at the whistle, a point held uncontested moves forward. Contested only on a strong reading from
  the other team; weak or none counts as uncontested.
- **Chest tug of war:** an FTM responder in the chest, ranged by the buttons along the line, gives its position.
  Points per second, counting up on the displays, in proportion to the distance from each end.
- **Boss blocks capture:** FTM to the boss's ESP, so it's reliable enough to block.
- **Boss needs players:** the boss is vulnerable only with many players around it.
- **Flag near a boss or objective;** CTF scoring when a flag tag is at its base button.
- **Vulnerable only with enough nearby:** a button can be taken only when enough resources, flags or trackers are
  near it, or becomes owned once a threshold is reached.
- **Treasure hunt:** a hidden or buried item with warmer/colder; press and hold to dig here (yes or no); or scan each
  resource to find the gem.
- **Contagious zombies:** a zombie tag coming close infects; the player's device beeps once infected.
- **Relic screams** when carried across the gate (from the gate button's speaker).
- **Holding several buttons together to capture** doesn't depend on any of this: it's in `plans.md`.

## Experiments

Each answers a question one of the pieces depends on. Test firmware where the network isn't needed; the shared
firmware where it is.

| | Question | Unlocks |
|---|---|---|
| X1 | Button range and RSSI against distance (piece 1) | everything |
| X2 | Tags. Done (piece 4): interval and its changes, TX power, services, disconnect alarm; the address looks fixed (3 h, two tags), confirm across days from the logs | 4, 7 |
| X3 | RSSI on the field: 1 m with a body between vs 5 m clear, peak over 2–5 s, several buttons hearing the same tag at once | 4, 10, 11 |
| X4 | FTM timing on the C6: SoftAP responder up and down (hoping well under 1 s); initiator session time; a blind session from MAC and channel, without a scan; BLE connection events lost meanwhile; the current and radio cost of an idle, unconnected STA | 3, 8 |
| X5 | FTM ESP to ESP: per-pair offset, spread, range outdoors at 20 dBm | 8, 9 |
| X6 | Spare airtime: what fraction of a tag's adverts a button hears, with how many links, at what scan duty | 3, 4 |
| X7 | ESP-NOW broadcast (and long-range mode) against Coded S=8: range, loss | 3 |

## Other ways to sense close range (not planned)

Kept from earlier notes, for things BLE RSSI can't do. What's needed close in is only "under 1 m" (holding the
flag, guarding the objective) from "over 5 m" (fighting to get to it), with the tracker in a pocket and the body in
the way.

- **BLE RSSI:** free space gives about 14 dB between 1 m and 5 m, but a body in the way can cost as much or more, so
  a blocked 1 m can look like a clear 5 m. Shielding (metal armour too) only takes signal away, so one strong
  reading (around −30 dBm) reliably means close, but a weak one proves nothing. Mounting the tracker in a known
  spot (on a flag away from the hands, or worn a set way by a boss) avoids calibrating each player.
- **Magnetic (low-frequency) field:** a near-field dipole falls with the cube of the distance (125 times from 1 m to
  5 m), and bodies don't block it. Car keyless entry works this way: a 125 kHz coil on the car, a 3-axis LF wake-up
  receiver (such as the AS3933) in the fob, and the answer over radio. New hardware on both sides.
- **IR, for some things only:** a boss with 38 kHz IR in its eyes (or placed around it), picked up by a TSOP38238 on
  the button, or the same on a flag. Not for every player. Several receivers can face different ways on one line:
  their outputs are active low with internal pull-ups, so in parallel any one that hears it pulls the line low. The
  sender must send bursts (a code), not a steady carrier, which the receivers' gain control would suppress.

## Flash budget (8 MB)

**Done on the `trackers` branch (2026-12-07)**, with the tracker log at 1.5 MB for testing: nvs and phy_init where they
were (settings survive), otadata, ota_0 and ota_1 (2 MB each, only ota_0 used), audio 1 MB, coredump, timeline, and
trackers (`0x550000`, 1.5 MB); about 1.2 MB spare. It needs one full USB upload per button, with `custom_audio =
upload` once so the clip lands at its new place. The old timeline is gone (it was moved, not erased).

Before: app 3 MB (the build is about 830 KB), audio 4 MB, timeline 128 KB, and 768 KB free. The
audio clip is now 4-bit ADPCM, about 660 KB, so the audio partition can shrink. OTA needs two app slots, and Wi-Fi,
FTM and ESP-NOW will grow the app. A possible layout:

| Partition | Size |
|---|---|
| nvs, phy_init, otadata | about 36 KB |
| ota_0, ota_1 | 2 MB each |
| audio | 1 MB (room for a short sound bank) |
| coredump, timeline | 64 KB, 128 KB |
| tracker log | about 1.5 MB while testing, perhaps 512 KB after |
| spare | about 1.2 MB (about 2.2 MB with a 512 KB log) |

Changing the table means flashing everything, including the audio, by USB on every button once; best done with
the OTA change, so it only happens once.

## Open questions

- Which experiments to run with the other admins present, and what they'd use in game.
- Does BLE interfere with 802.11mc FTM (X4)?

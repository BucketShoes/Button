# BLE protocol (version 4)

The button is a BLE peripheral with two connectable advertising sets:

- **Legacy, on 1M,** so Chrome's Web Bluetooth can find it (Chrome can only connect through legacy adverts). It
  advertises the service UUID and puts its name in the scan response.
- **Extended, on Coded PHY** (primary and secondary), for range. The service UUID and name go in the AUX packet.

The name is the one set in the settings, or `Button-XXXX` (the last 4 hex digits of the BT MAC, which are also
its node id on the network). Up to 9 connections at once: other buttons plus phones, with 2 always kept free for
phones.

After a phone connects on 1M, the button asks for the link to move to Coded PHY (S=8). If the phone's controller
doesn't support Coded, the link stays on 1M. Once the PHY has settled, the button asks for a 30–50 ms interval on
1M (80–100 ms on Coded) and a 20 s supervision timeout. A central that connects on Coded already keeps its own
parameters.

Buttons find each other with short Coded scans (600 ms, every 3 s for the first minute after boot, then about
every 15 s; none while powered off) and connect directly on Coded as central, at about a 250 ms interval with a
20 s supervision timeout. If two buttons connect to each other at the same moment, the link whose central has the
lower node id is kept. See [Network](#network) for what they send each other.

All values are little-endian. UUIDs are `5c0b000N-7a1e-4d2b-9f3a-6b1e2d3c4f50`:

| N | What | Access |
|---|---|---|
| 1 | service | |
| 2 | state (36 bytes) | read, notify (5 Hz on, 1 Hz off) |
| 3 | config (62 bytes) | read, write, notify (on change) |
| 4 | command | write |
| 5 | link (9 bytes) | read |
| 6 | network frames | write, write without response, notify |
| 7 | wake log (up to 248 bytes) | read |
| 8 | radio stats (468 bytes) | read |
| 9 | firmware: `git:<commit hash>[-dirty] elf:<first 10 hex of the ELF SHA-256>`, build date, build time, then (from 2026-12-25) the board, the update loader's version (`-`: none) and the node id, and (from 2026-12-30) 1 if the loader has the app's address, else 0, one per line (text) | read |
| 10 (`5c0b000a-…`) | radio stats details and scan chain log (up to 152 bytes) | read |
| 11 (`5c0b000b-…`) | USB debug status (32 bytes, see op 26; not used by the page) | read |

The control page uses 5 to 10 (11 is for debugging). Characteristics 2–4 still work for talking to one button directly.

## Radio stats

Counters for auditing radio and awake time (src/stats.h). Characteristic 8, `stats_t` sets: header u8 version (2),
u8 words per set (29), u8 sets (4), u8 0; then the sets, all since the start, split by what the button was
doing: on (and peek), auto-off and off, each while no phone link and no USB host was connected, then the time
with a phone link or a USB host (which keeps the chip awake), in any state. They add up to everything since the
start. Each set, u32s: ms spent in it, light-sleep wakes, awake ms, wake lengths in 8 bins (<0.5, <1, <2, <5,
<10, <20, <50, 50+ ms), network frames and bytes sent, received, bytes sent and received on phone links, Coded
scans and their ms, and estimated airtime in ms, transmit then receive, for legacy adverts, Coded adverts,
connection events, frame data and scans (including connect attempts).

The airtime estimate comes from the schedule the button set up and the frames it sent and received, not the
radio: per advert event its packets and the listening after each connectable one; per connection event one
empty packet each way (a peripheral only every latency + 1 events); a frame's bytes on top, as it takes an
empty packet's place; scans and connect attempts as receive time. Not counted: ramp-up, turnaround, retries,
scan responses, events added to send data on a link with latency. Coded is counted as S8.

Characteristic 10, `stats_detail_t`, since the start: header u8 version (1), u8 words (23), u16 0; frame bytes per
frame type 1-6 (tx then rx), connects to buttons tried and made, scans that ran their time, due scans not
started by reason (powered off, a connect in progress, connections full, a scan already active, start failed),
scan-chain repairs by the 5 s check (no scan scheduled, a connect that never reported, a scan that never
ended); then the scan chain log (RAM only, the last 13 steps): u8 count, u8 0, u16 now; entries oldest first,
each u16 time, u8 step, u8 arg (times in 100 ms units, wrapping; steps as stats.h SL_*). The button also logs
the last minute's counts once a minute.

## Wake log

Every start of the button (a reset of any kind, or a deep-sleep wake) since it was last powered up, the last 20,
kept in RTC RAM (a brown-out keeps it; only a power-on clears it). Header: u8 version (1), u8 count, u8 entry size
(12), u8 0, u32 the LP timer now (ms). Then the entries, oldest first:

| Offset | Type | Field |
|---|---|---|
| 0 | u32 | LP timer at the start (ms) |
| 4 | u8 | reset reason (`esp_reset_reason_t`; 8 = deep-sleep wake) |
| 5 | u8 | wake cause (`esp_sleep_wakeup_cause_t`: 3 = ext1, 4 = timer) |
| 6 | u8 | ext1 pins that woke it, bit n = IOn |
| 7 | u8 | low nibble: the deep sleep it was in (0 shipping, 1 low, 2 dead, 3 overdischarge, 15 none); high nibble: the saved power choice (0 on, 1 off, 2 shipping) |
| 8 | u8 | what it did: 0 nothing yet (still running, or it reset), 1–4 deep sleep (+ the kind) after starting, 5–8 straight back to that sleep, 9 peek, 10 on, 11 off, 12 auto-off; bit 7: the radio had started |
| 9 | u8 | last rest reading of the battery, (mV − 2500) / 10 (0 = none) |
| 10 | u16 | ms awake since the start (after the boot loader) at that decision |

## Link

Each read describes the reading central's own connection.

| Offset | Type | Field |
|---|---|---|
| 0 | u8 | TX PHY: 1 = 1M, 2 = 2M, 3 = Coded (0 = unknown) |
| 1 | u8 | RX PHY |
| 2 | u16 | connection interval, in 1.25 ms units |
| 4 | u16 | peripheral latency |
| 6 | u16 | supervision timeout, in 10 ms units |
| 8 | i8 | RSSI of the link in dBm (127 = unknown) |

## State

| Offset | Type | Field |
|---|---|---|
| 0 | u8 | protocol version (3) |
| 1 | u8 | flags: bit0 running, bit1 won, bit2 game paused (op 16; ends with op 17, start, reset, or a hold to the pause point on the button itself, which leaves it in a regular pause), bit3 face held, bit4 identifying, bit5 USB power, bit6 music clip playing |
| 2 | i8 | owner (-1 uncaptured, 0 team 1, 1 team 2) |
| 3 | i8 | winner (-1 none) |
| 4 | i8 | next capture target with no taps, or the current hold's target while held (-1 random) |
| 5 | u8 | hold stage while held: 0 building, 1 captured, 2 paused, 3 reset |
| 6 | u16 | held ms |
| 8 | i32 ×2 | team 1 and team 2 clock values in ms, as shown (one timer: the shared clock, the same in both; set time works on either) |
| 16 | u16 | VSYS mV |
| 18 | u16 | VBUS mV |
| 20 | i16 | battery % estimate (can be below 0 or above 100) |
| 22 | u8 | connected centrals |
| 23 | u8 | reason for the last restart (esp_reset_reason_t: 1 power-on, 3 software, 9 brown-out, 4 crash, 5-7 watchdog); a wake from deep sleep is not a restart |
| 24 | u32 | seconds since the last restart (LP timer, so it runs on through deep sleep) |
| 28 | u32 | restarts since power-on, counting the first (more than 1 means it has rebooted); kept in RTC RAM, so only a power-on (the cell and USB both gone) clears it |
| 32 | u8 | power: 0 on, 1 peek (woken, showing battery), 2 off, 3 auto-off (dark after an idle time, still in the game and the network; a tap or any command is back on) |
| 33 | u8 | bit0 dimmed (idle, config byte 40), bit1 battery low (below 3.5 V), bit2 sparse LEDs (idle, config byte 38) |
| 34 | u16 | battery mV: the open-circuit voltage estimate (the highest recent reading, falling at most 30 mV a minute under load, faster when the loaded average is far below it; an unloaded reading is taken as it is); 0 = unknown or on USB |

## Config

This is the `config_t` struct in [src/config.h](../src/config.h). The button saves it to NVS when it's written.

| Offset | Type | Field |
|---|---|---|
| 0 | u8 | config version (11); writes with a different version are ignored. A saved version 10, 9 (trials of the radio schedule) or 8 is loaded with the radio schedule at its defaults, never changed; a saved version 7 is loaded with the Wi-Fi power at its default; a saved version 6 is loaded with an FTM offset of 0; a saved version 5 is loaded with the scan settings at their defaults; a saved version 4 or 3 is converted when loaded (version 3 with its volume converted to percent); a saved version 2 also with the idle times at their defaults |
| 1 | u8 | mode: 0 teams only, 1 one timer, 2 two timers, 3 distance (from 2026-12-22: the game runs as teams only, and state snapshots record it as 0; a build before then takes 3 as two timers) |
| 2 | u8 | sound set: 0 sci-fi (synth), 1 medieval (drums, horns, bells); the default is 1. It sets the capture build-up, the capture calls, the countdown and the win; admin sounds stay the same |
| 3 | u8 | flags: bit0 count up; bit1 show numbers; bits 2–3 owner after reset (0 uncaptured, 1 team 1, 2 team 2); bits 4–5 first capture of an uncaptured button with no taps (0 random, 1, 2); bit6 awake LED (debug: the red status LED is lit whenever the chip is out of light sleep, so every wake shows as a flash; default off); bit7 mesh off (from 2026-12-28: no links to other nodes, a line overrules it; "Copy to all" leaves each node's own; before, 0) |
| 4 | u8 | volume, percent: 0 mute, 1..100 = -40..0 dB, up to 125 = +10 dB, 0.4 dB a step (default 100, 0 dB, from 2026-12-05; 80 before; a brown-out reset caps it at 85 until changed). Version 3 was 0..255 for 0..100 % |
| 5 | u16 | hold ms (500..60000); after a capture, once its call has finished: pause at +4 s, reset at +9 s, power off at +14 s |
| 7 | u8 | LED brightness 0..255 (default 255, from 2026-12-05; 128 before; a brown-out reset caps it at 210, 50 % duty, until changed) |
| 8 | u32 ×2 | durations in ms, per team (one timer uses the first) |
| 16 | u8 ×6 | team 1 RGB, team 2 RGB, as screen colours: the button decodes them (gamma 2.2) for the LEDs, so the LED matches the colour picker. Version 2 colours, sent to the LEDs as they were, are converted when loaded so they look the same |
| 22 | char ×16 | name, NUL-terminated (empty = default) |
| 38 | u16 | idle minutes to half the LEDs (11; 0 = never) |
| 40 | u16 | idle minutes to 10 % brightness (31) |
| 42 | u16 | idle minutes to auto-off (61; 11 at most with a low battery) |
| 44 | u16 | idle minutes to off, from auto-off (121; never while a countdown runs on it) |
| 46 | u8 | scanning for BLE devices (`design/trackers.md`): bit0 scan while on or auto-off (default on), bit1 send what it hears to the network (default on), bit2 range other nodes with Wi-Fi FTM for the map (default on; `design/map.md`), bit3 light sleep allowed while on, peeking or auto-off (clear: stays awake, on a battery too; set by default from 2026-12-18, clear by default before; cleared after a crash with it set), bit4 PWR_EN held on while on or auto-off, as on USB (from 2026-12-20, set by default; 0 before then, when auto-off switched it on for each display flash) |
| 47 | u8 | until version 10: how often it sends what it hears, in 100 ms (1..100; default 10). Not used from version 11: reports follow the network's period (55) |
| 48 | i16 | version 7: this node's own FTM offset in cm (its share of every range it's in; the page takes it off). Set by Calibrate (command 24) or by hand; kept through Defaults, not copied by "copy to all" |
| 50 | u8 | version 8: Wi-Fi transmit power for FTM ranging, in 0.25 dBm: one of the radio's steps 8, 20, 28, 34, 44, 52, 56, 60, 66, 72, 80 (2, 5, 7, 8.5, 11, 13, 14, 15, 16.5, 18, 20 dBm; default 34, 8.5 dBm). Other values are taken down to a step |
| 51 | u8 | version 11, and 52-66: the network's radio schedule (`design/map.md`, "Radio schedule"; versions 9 and 10 had a trial of it here). FTM ranging per window: 0 auto (both ways if that window is 1600 ms or less), 1 one way, 2 both ways |
| 52 | u8 | the mesh scan's phase: 0 inserted (600 ms of its own at the cycle's start), 1 in place of the cycle's last FTM window, 2 during the first tracker scan |
| 53 | u8 | the tracker scan before each window, in periods (55), 1-60 (default 1) |
| 54 | u8 | a mesh scan every this many windows; 0 auto (the most that keep a cycle within 15 s) |
| 55 | u16 | the network's period, ms, 100-60000 (default 1000): of the tracker scan, the scan reports and the scan log's records (`design/logging.md`) |
| 57 | u16 | the node that last changed 51-56 |
| 59 | i64 | when: network ms (0: never). A node keeps the newest (59, then 57) it has heard, from any node's settings events, and logs a settings event when it takes one on. A write changes 51-56 only when it carries the node's own 59 and 57 (the page's copy was up to date: the node then stamps it now) or a newer pair; otherwise the node keeps its own |

The idle times are 34560 minutes (24 days) at most: the button counts idle time as a signed 32-bit ms difference.

Version 5 was version 6 without bytes 46–47. Version 4 (the page still reads it, from older logs and buttons not yet updated) had a byte each for count up (3), show numbers (4), owner after reset (5) and first capture (6), then volume (7), hold ms (8), LED brightness (10), debug options (11, bit0 awake LED), durations (12), colours (20), name (26), and a byte each for the idle times (42–45).

- **Mode or direction changes:** the game resets.
- **Other changes:** they take effect at once only if nothing has happened since the last reset.

## Commands

The first byte is the opcode.

| Op | Args | |
|---|---|---|
| 1 | | start (clocks run) |
| 2 | | pause |
| 3 | | reset |
| 4 | [u16 ms] [u32 start] | identify (default 3000, max 10000). With a start (network ms, up to 5 s ahead) it begins then, so "identify all" flashes every button together, and its beeps start to the sample; one that hears it too late starts at once |
| 5 | u8 team, i32 ms | set clock value |
| 6 | u8 team, i32 ms | add to clock value (negative to subtract); undoes a win if the winner is no longer at the line |
| 7 | i8 owner | set owner (-1 uncaptured) |
| 8 | u8 id [u32 start] | play a sound (see below). With a start (network ms, up to 5 s ahead), it starts then, to the sample, so "play" for all buttons plays them together; one that hears it too late plays at once (no deadline) |
| 9 | | stop sounds and the music clip |
| 10 | | (removed: was lock) |
| 11 | | show battery |
| 12 | | restore default settings |
| 13 | | power off |
| 14 | | power on |
| 15 | | reboot (settings kept), after about 4.5 s (1 s so the network passes it on). First it is off the USB bus for 3 s (its D+ pull-up off, with no light sleep from the command on), as if unplugged, so a PC that marked its port as failed finds it again |
| 16 | | game pause: stop the clocks, remembering whether they were running |
| 17 | | game resume: undo a game pause (runs again only if it was running before) |
| 18 | | shipping mode (was "factory off"): deep sleep with BLE off after about 1.5 s (so the network passes the command on), on battery or USB. Saved: any reset comes back to it. A 7 s hold and three taps turn it on (`design/power-lifecycle.md`); USB appearing peeks, then it goes back to shipping unless the peek turned it on; USB going just sleeps again |
| 19 | | (removed: was the awake LED switch, now config byte 3, bit6) |
| 20 | u16 id, u8 type, u8 ends, u16 retake s, u16 advance s, u8 n, n × (u16 node, i8 owner) | a line, to every button: those listed are the line in that order; a button in that line that isn't listed leaves it (back to its own mode), so n 0 ends the line. type bits 0–3: 0 tug-of-war, 1 forge-a-path; bits 4–5, two neighbours held at once, each coming from the other (from 2026-12-25): 0 only the first captures (the other waits for its result), 1 a hold stops when it hears the other captured, 2 both can; ends: low nibble the team beyond #1, high nibble beyond #n (0 none, 1, 2). Joining sets teams-only mode; owner 0 / 1 also sets the owner and its team after a reset while in the line, 2 sets uncaptured, −1 leaves them (the button's own after-reset setting is never changed) |
| 21 | i8 owner, i8 winner, u8 flags, i32 ×2 clocks, u32 ms owned | restore (a rewind from the page): the game state as it was at an earlier moment, into a game pause. flags bit0: it runs again at the game resume. u32: how long it had been owned by its owner while running (a line's lockouts carry on from there; 0xFFFFFFFF: unknown, none). Logged as a snapshot with cause 6 |
| 22 | u8 mode, u8 flags, i32 x, i32 y | where the map has it (`design/map.md`): mode 0 free, 1 locked, 2 mobile; flags bit0 a position given (a lock, or a free node's saved place), bit2 it's x, y in cm east and north of the map's origin (which only the phones hold; without bit2 the position is dropped). Kept, and logged as a place event |
| 23 | u32 network ms | (no longer used, ignored: was a full FTM round at that time; ranging runs in slots all the time, `design/map.md`) |
| 24 | i16 cm | set only this node's FTM offset (config byte 48), as a settings change: what Calibrate sends |
| 25 | | erase the scan log (`design/logging.md`): a new epoch; the old is no longer downloaded |
| 26 | u8 sub, args | USB debugging, this button only (not on the page; for finding what brings back a port the PC marked as failed). Sub 1 u8 mode: what USB power does to light sleep until a restart (0 keeps it awake, the usual; 1 awake even without USB; 2 ignored, as serial `u0`, and off the bus). Sub 2 u8 pulls: override the USB pad's pulls (bit0 D+ up, bit1 D+ down, bit2 D− up, bit3 D− down), 0xFF the override off. Sub 3 u8: USB pad on/off. Sub 4 u8: the USB block's bus clock on/off. Sub 5: reset the USB block. Sub 6 [u16 ms, default 3000]: off the bus that long (no pulls), then back. Sub 7 u8: D+ pull-up strong (1) or weak (0). Nothing but sub 6 undoes itself; a restart doesn't reset the block |
| 27 | | Mesh on: the mesh setting on (config byte 3 bit7 clear), and power on if off. To one node or all; nodes that see it recently look for the ones out of the network (`design/ble-network.md`, "Turning nodes on") |
| 28 | | Mesh off: the mesh setting off; links to other nodes dropped after 3 s, none made; the node runs as normal (a line overrules it) |
| 29 | `LOAD` (4 bytes) | restart into the update loader (`design/update.md`): this button only, a direct write only. Refused on a low battery without USB, or a dead one |

Sound ids:

| Id | Sound | Id | Sound |
|---|---|---|---|
| 0 | team 1 capture | 7 | countdown blip |
| 1 | team 2 capture | 8 | whistle |
| 2 | win fanfare | 9 | horn |
| 3 | pause | 10 | battery chirp |
| 4 | reset | 11 | startup |
| 5 | ding | 12 | diagnostic |
| 6 | doom | 13 | music clip |
| 14 | capture build-up, as for a 3 s hold | 15 | the same, 8 s |
| 16 | the same, 20 s | 17 | stop the build-up |
| 18 | let go early (medieval) | | |
| 19 | line: opened by a neighbour (alert) | 20 | line: count ran out (bell) |
| 21 | drum | 22 | snare roll |
| 23 | timpani | 24 | bell |
| 25 | natural horn | 26 | trumpet |

The game sounds (0, 1, 2, 7 and the build-ups) follow the sound set (config byte 2); the others are the same in both.

There is no pairing or PIN yet, so anyone with the page can connect, and a command sent to one button reaches
them all.

While off, the button only advertises legacy, slowly (every 2–2.5 s, +6 dBm), so the page can still connect directly. It stops the Coded adverts and scans, and about 3 s after turning off (time for the others to hear it is off) it drops its links to other buttons and refuses new ones; phone connections stay, asked for a 400–500 ms interval instead of 30–50 ms (checked every 5 s and asked again, up to 3 times per change between on and off, if a link is outside the interval it should have). So an off button drops out of the network: the others have its last events ("off"), and it can only be woken or powered on over a direct connection or with its lid. Identify, battery and play sound wake it briefly (peek), which also lets it rejoin the network while peeking. Other commands just change its state, and power on turns it on.

## Network

Everything a button says about itself is an event, logged in its timeline (a flash ring) and passed on: every
event crosses every link once, each origin's in its own order. What admins do is an event too, from the page's
own origin; each button carries out the ones for it, in order, whenever they reach it. A phone connected to any
one button sees, and can control, the whole network. The design is in `design/event-sync.md` (and
`design/ble-network.md` for the links) in the repository.

### Frames

Everything on characteristic 6 is a frame: centrals write them, the button notifies its own to subscribed centrals.

| Offset | Type | Field |
|---|---|---|
| 0 | u8 | frame version (2; a frame of another version is ignored, and the page says to update) |
| 1 | u8 | type: 1 hello, 2 items, 3 heartbeat, 5 event summary, 6 log request, 7 scan reports, 8 mute, 9 names request, 10 names, 11 ranges request, 12 ranges, 13 scan log request, 14 scan log, 15 names with intervals, 16 backfill, 17 link PHY (a page: u8 1 it wants this link fast, 0 no longer; the button picks 2M, 1M or Coded S8 by the signal and asks for it, since a browser can't) (`design/logging.md`; pages on a direct link only: 13 is u8 0 for the info, or u8 1 and u32 seq for the first sector after it; 14 is u8 0 and the info (u32 epoch, u32 oldest seq, u32 newest seq, u16 sectors, u32 partition bytes), u8 1, u32 seq, u16 offset and a sector's bytes, u8 2, u32 seq, u16 length at its end, or u8 3 for no more) (4 was the summary, no longer used) |
| 2 | u32 | sender's network time in ms (0 from phones) |
| 6 | | body, by type |

- **Hello:** u16 node or origin id, u8 kind (1 button, 2 admin), u8 flags (bit0: this admin link is *active*; bit1, a button's: it serves a page's backfill, from 2026-12-17; from 2026-12-28, a button's bit2: turn your mesh on, and power on if off; bit3: and tell other nodes, for 30 s; `design/ble-network.md`, "Turning nodes on"). A button takes a hello's network time even when it then drops the link (off, or its mesh off). A button's hello (from 2026-12-19) then has u32 the high 32 bits of its network ms, the same reading as the header's low 32, so a button joining moves forward to the whole 64-bit time (older hellos end at the flags, and only the low 32 bits are compared).
  A phone sends one after subscribing, and again to switch between active and passive. The button answers with
  its own hello, which tells the phone its node id. Button links exchange hellos too. A button sends nothing else on a link until its hello has gone (from 2026-12-20): the other end takes no items or time from a link before its hello, so anything sent first would be dropped there.
- **Items:** any number of `u16 origin, u8 stream (4), u32 the low 32 bits of the event's network ms, u8 len,
  payload`. Events only (below). Between buttons (from 2026-12-29), an item with no payload and stream 5 or 6 goes
  before each origin's first event in a frame: its time is of the event before that one in the sender's log. 5: a
  receiver that hasn't got that one takes none of that origin's in the frame, and sends its event summary again. 6: the
  sender has a gap there itself, so they're taken anyway. Skip any stream you don't know.
- **Heartbeat:** u32 a hash of the sender's event summary (to phones: 0). Sent once a second on every link, active
  or passive. If two buttons' hashes still differ after 30 s (not just events on their way), they send each other
  their event summaries again: a safety net, not part of the normal flow. Between buttons it then carries the link
  report, u16: bits 0-1 the sender's transmit PHY and coding (0 2M, 1 1M, 2 Coded S2, 3 Coded S8), bits 2-5 its TX
  power on this link (−24 + 3n dBm, the nearest step), bits 6-12 its filtered RSSI of the receiver (0 unknown, else
  n − 121 dBm: −120 to +6), bit 13 it's mobile (its place mode), bits 14-15 spare (0). Each end's PHY and TX power choices use both
  directions from it (`src/ble.c`, `link_tick`). A receiver that doesn't know it ignores the extra bytes.
- **Event summary:** u8 flags (bit0 first part, bit1 last part), then entries of `u16 origin, u32 the low 32 bits of
  the newest event time held from it`. It says what the sender has; anything not listed by the last part is taken to
  be missing. Buttons send it once when a link comes up (and again after a heartbeat mismatch); a page sends it
  whenever it makes a link active, and gets events only after that. From then on each side sends the other whatever
  it has that's newer, oldest first.
- **Log request** (phones only): u32 network ms. The button sends the log from each origin's latest snapshot at or
- **Scan reports:** report items, each starting with its own length, as many as fit: `u8 len` (the bytes after it),
  `u16 origin, u8 seq, u16 time` (network ms / 100, low 16 bits: the end of the period), `u8` kind and names (bits
  0–4 the number of names, 5–7 the kind: 3 hits and misses, 1 FTM ranges; 2 and 0 from older buttons).
  A hits-and-misses item (kind 3, from 2026-12-10) has `u8`: bits 0–6 listening (0–100 % of the period, as far as
  the button knows: its own scan stops), bit 7 the entries are a bitmap; name records as kind 2's; then either a
  list of `u8 index, u8 value` to the end, or (bit 7) `u8 nb`, `u8[nb]` bitmap of the indexes with news (bit k of
  byte j: index 8j + k) and a `u8 value` per set bit in index order, whichever is shorter. A value with bit 7 set
  is a hit: bits 0–5 the loudest, in the scan log's bins, bit 6 more than once; bit 7 clear is a miss: bits 0–6
  how many due adverts didn't come while the scan was listening (`design/locating.md`). A device with no entry
  had no news. A devices-heard item (kind 2, sent 2026-12-09 only) has `u8` listening (0–100 % of the period), that many name
  records (`u8 index, u8 info` (bits 0–1 the address type, 2–7 the kind: 0 unknown, 1 iTag, 2 button, 3 Apple,
  4 Samsung, 5 Microsoft, 6 Google, 7 something else with a name), `u8[6] address` as on air, least significant
  byte first, `u8` advert interval: 0 not known, else 20 ms × 1.03^(code − 1)), then entries to the end:
  `u8 index, u8 value` (bits 2–7 the period's loudest, in the scan log's bins; bits 0–1 the adverts: 1, 2, 3–4,
  5+). Every device heard in the period has an entry, and one not heard has none (`design/locating.md`). An older
  button's kind 0 item has no listening byte, 8-byte names (no interval), and entries `u8 index, u8 value` (bits
  0–6 −RSSI dBm, the peak over 3 s; bit 7 more than one advert; 0: gone) for what changed only. An item is 100
  bytes at most. Not events: kept in RAM and passed
  on live (`design/trackers.md`, "Spreading"). Phones get them on the active link. A ranges item (kind 1) has no
  names; its entries are `u16 node, u16 cm (0xFFFF: no answer), u8 spread (5 cm units)`, what the origin measured to
  each node (`design/map.md`). Both kinds share the origin's sequence numbers.
- **Mute** (buttons only): entries of `u16 origin, u8 seconds`: "don't send me this origin's reports for that long"
  (0: send them again). A button sends it when a link brings it a report it already has.
- **Names request** (phones only): the button sends every device name it knows, its own and those from the others'
  reports, as **names with intervals** frames (15): `u16 origin`, then 9-byte name records (as in a kind 2 item)
  to the end. (Buttons before 2026-12-09 sent **names** frames (10), with 8-byte records.)
- **Ranges request** (phones only): the button sends every FTM range it has kept (the latest per pair, its own and from
  the others' items), as **ranges** frames: entries of `u16 from, u16 to, u16 cm, u8 spread, u16 age in seconds`.
  before that time (0: from each one's latest snapshot; 1: everything it has), whatever the page said it has. The
  page's one cursor goes back for it, so live events wait behind it. Pages from before 2026-12-17 send it (Get the
  last hour, Get everything); from then, "everything" starts at the oldest record held, not the oldest of the few
  snapshots remembered per origin (which reached only hours back).
- **Backfill** (phones only, from 2026-12-17): u32 from, u32 to (network ms, low 32 bits; from 1: from the start of
  the log; from 0: stop). The events in that window, read from the log's sector that `from` is in to where the log
  ended when asked, on a
  cursor of its own: a frame of it goes only when the live cursor has nothing to send, and while fewer than 3 frames
  of any kind are in flight on that link (its stream cap is 4, so one is always left for live and the rest; "nothing
  in flight" ran it at about a third of its speed). Items as live ones (a snapshot carries its whole time,
  the rest the low 32 bits, placed within 24 days of the last one the page has from that origin), so the two
  cursors' items can arrive mixed. The button sends back u8 255 and u8 1 when the window is done and it holds
  something older (0: nothing older), or u8 254 when stopped. Dropped when the link goes or turns passive. Only
  from a button whose hello has flags bit1. The page asks a window at a time, newest first (`docs/index.html`,
  `timeline.hist`).

### Events

The payload is u8 type, then its data. The time is the item's version (the low 32 bits of network ms, unique per
origin); a snapshot's data starts with the high 40 bits of its time, and every other event is placed as the first
time at or after the one before it from the same origin. So a receiver takes an origin's events only in order, and
from a snapshot; a sender starts each origin at a snapshot when the receiver has nothing it can join on to. Every button keeps every button's events
(`design/lines-timeline.md`, "Timeline"). Each snapshot is followed by the settings, the line, the status, the
connections and the place, so it's a whole place to start reading from.

| Type | Event | Data |
|---|---|---|
| 0 | snapshot | u8[5] time high bits, u8 cause (0 start, 1 every 30 min, 2 reset (until 2026-12-31, now event 20), 3 settings, 4 line, 5 hold to pause, 6 rewind, 7 a page's own: nothing else follows), u8 flags (bit0 running, bit1 game paused, bit2 was running before it, bit3 fresh, bit4 counts up, bit5 in a line), i8 owner, i8 winner, i32 ×2 clocks, u8 mode, u8 power, u32 owner changed at (network ms, moved on by the time it wasn't running, so now minus this is how long it has been owned by its owner, running; 0 unknown), u16 admin |
| 1 | captured (a hold) | i8 team, u16 ms since it was taken (logged at the hold's result); also running, and out of any game pause |
| 2 | owner set by an admin | i8 owner, u16 admin |
| 3 | clock set by an admin | u8 team, i32 the value after it, u16 admin |
| 4 | started or stopped | u8 running, u16 admin |
| 5 | game pause or resume | u8 paused, u8 was running, u16 admin (a resume runs it if it was running and isn't won) |
| 6 | win | i8 winner (−1: undone); a win stops it |
| 7 | lid pressed | i8 the team it's for, u8 flags (bit0 a line says no, bit1 game paused, bit2 won) |
| 8 | hold result (let go) | u16 ms held (the button's own clock), u8 stage reached (0 build-up, 1 capture point, 2 pause, 3 reset, 4 power off), u8 result: 0 nothing, 1 capture, 2 pause, 3 reset, 4 power off (older firmware: no result byte) |
| 9 | power | u8 (0 on, 1 peek, 2 off, 3 auto-off) |
| 10 | start (boot) | u8 restart reason, u32 restarts since power-on. A hold with no result before it was abandoned |
| 11 | network time jumped | ms: u32, or u64 when it doesn't fit (from 2026-12-20; anything added later goes after a full 8 bytes). To take out of a running clock's time, and to place this button's earlier events: from 2026-12-20 it's logged at the time before the jump, ahead of anything else, so it applies to every event before it in the log (before, it was at the new time, after any snapshot that came first) |
| 12 | hold stage reached | u8 stage (as type 8), u16 ms held, u8 flags (from 2026-12-25; bit0 a line says no): shown as it goes, not final until the result. Stage 0 with bit0: locked out part way, by a neighbour's capture |
| 13 | settings | `config_t` (67 bytes, as characteristic 3; 62 in version 10, 60 in 9, 51 before version 9, 50 before version 8, 48 before 7, 46 before 6) |
| 14 | line | u16 id (0: none), u8 type, u8 ends, u16 retake s, u16 advance s, u8 its team after a reset in the line (0 uncaptured, 1, 2), u8 n, n × u16 node ids in order |
| 15 | status | u8 flags (bit0 USB, bit1 dimmed, bit2 half the LEDs, bit3 battery low, bits 4-5 from 2026-12-24 its FTM ranging, for the radio schedule's list: 0 not stated, 1 not ranging, 2 ranging fixed, 3 ranging mobile), posted on any change and at least every 29.5 min of network time, i8 battery %, u16 battery mV (the estimate), u16 VSYS mV, u16 VBUS mV, u16 time awake per mille, u8 phone connections, u8 255 (until 2026-12-31: u8 n, then n × its links as in event 21), then (from 2026-12-21) i8 chip temperature in °C (−128: no reading; missing from older firmware) |
| 16 | admin action (a page's) | u16 target node (0xFFFF all), u8 kind (0: a command, as for characteristic 4; 1: settings, 62 bytes), then the data |
| 17 | line proposal (forming) | u16 id, u8 n, n × u16 node ids |
| 18 | line confirmed (forming) | u16 id, u8 n, n × u16 node ids: from the proposer whose proposal won, the line as it has it (latecomers included), final; every member takes it as it is |
| 19 | place | u8 mode (0 free, 1 locked, 2 mobile), u8 flags (bit0 a position given, bit1 can range with FTM, bit2 the position is x, y; before 2026-12-09 it was a latitude and longitude in 1e-7 degrees, now ignored), i32 x, i32 y (cm east and north of the map's origin), u8[6] its Wi-Fi SoftAP MAC (the FTM responder): logged at each start, on change and after every snapshot |
| 20 | reset (from 2026-12-31) | i8 owner, u8 flags (as a snapshot's), i32 ×2 clocks, u32 owner changed at (as a snapshot's), u16 admin (0: a hold, whose result comes just before it). A reset by a settings or line change is in that snapshot instead |
| 21 | connections (from 2026-12-31) | u8 n, n × (u16 node id, i8 RSSI, u8 PHY), by node id: each node it has a working link to (10 at most), when one comes or goes |

Admin: the origin id of the page whose action it was, 0xFFFF for a page connected straight to the button's
characteristics, 0 for something done on the button.

When each is logged:

- **Game state:** by comparing it with what was last logged, after anything that may change it; a hold's at its
  result (it's played and shown as it goes, but only final when it's let go). Held on to power off, nothing of the
  hold happened: the game is as it was at the press, still running, and the result is logged before it goes off.
- **Connections:** when a link to another node comes or goes.
- **An event a snapshot brings with it** (settings, line, status, connections, place), when it's what makes a 30 min
  snapshot due, is only in the snapshot.
- **Status:** when the flags or the phones change, and the battery when its percent has moved 2 or more
  (at most once a minute).
- **Settings and line:** on every change, and after every snapshot.

**Admin actions** are carried out by the button(s) they're for, in the page's order, whenever they arrive: there's
no deadline, except identifying one button (not more than 3 s late, as a late flash can be taken for another).
Identify all is at the network time it names, or at once if that's past. An action from before the button's
current start (less a minute) is history: the button wasn't there for it, and it isn't carried out. The button's
own events record what it did ("owner set by admin X").

**Lines** are a list of members in order; a button's place is where it is in the list. A team can take a button in a
line when it owns a neighbour (or the end beyond it), the button isn't already theirs (and, forge-a-path, isn't owned
at all), the retake time has passed since the button's own capture, and the advance time since that neighbour's
(each from the owner-changed time in its events). A neighbour never heard from doesn't block. The id is random or
from the members, shared by the line's buttons; its letter and colours are one of 19, by murmur3's finaliser over the id (`LINE_KIND` in `src/main.c`; until 2026-12-25 a number 1–6 and a colour, id mod 6). Command 20 sets a whole
line at once. Forming by holding: see `design/event-sync.md`, "Lines".

### Network time

Each button keeps `network ms = its own ms + an offset`, and moves the offset forward whenever a button's frame
shows a later time, so all buttons settle on the furthest-ahead clock. Inside a button it's 64-bit; frames and
items carry the low 32 bits. A button carries it across deep sleep and every reset but a power-on (with the LP
timer, so it adds the time away), so it keeps counting while a button sleeps. After a power-on it starts from just
after the newest event in its timeline log (0 if it has none), until it hears a button that's further ahead. It only
places events in time; what a button times (a hold, a lockout) is on its own clock. Phones take it from the button
they're connected to.

### Phones

A phone can be connected to several buttons. One link is active and gets every event; the rest are passive and
only get heartbeats. When the active link goes quiet the page makes another one active (a hello with bit0 set)
and sends its event summary, so it gets only what it missed.

A page's own events (its actions) go through the active link, with the page's origin id (kept across reloads). Each
frame starts with the anchor, the newest of its events it has seen come back from the network, and the button takes
them only joined on to what it has (or starting at a snapshot): a frame that doesn't join on is left, and the page
sends it again every 2 s until its events come back, through whichever link is active. So none is lost or carried
out twice. A page's first event each session, and the first after half an hour, is a snapshot (cause 7).

## USB debug status

Characteristic 11 (op 26), 32 bytes: u8 version (1), u8 mode (op 26 sub 1), u8 the firmware's USB stay-awake lock
held, u8 USB power (VBUS sense's level), u16 VBUS mV, u32 the USB block's conf0 register (bit 9 the pad, bits 2–6
pulls and the override; the register is read only while the block's clock is on and it isn't in reset), u8 bus
clock on, u8 block in reset, u16 SOF frame number, then u16 again 3 ms later (different: the PC is sending frames),
u8 bus-reset state, u8 IDF's "connected", u32 int_raw, u8 the last sub, u8 its first arg, u16 seconds since it
(0xFFFF: none), u8 on the USB bus (from 2026-12-29; before, 0), u8 0, u32 uptime s.

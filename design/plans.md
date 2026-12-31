# Plans and ideas

This is a running log of what's planned, what's an idea, and what we've decided. Newest decisions go at the
top of their section. The detailed designs are in `design/`: `ble-network.md`, `lines-timeline.md`,
`power-lifecycle.md`, `audio.md`, `wifi.md`, `trackers.md` and `map.md`.

## Done

- **The map, first stage** (`design/map.md`): nodes range each other with Wi-Fi FTM in slots on network time (a
  window of lockstep round-robin rounds on channels 1/6/11, every pair both ways, then 8 s of BLE device scan: 9 s
  slots with 4 nodes); a place event per node (free, locked or mobile, x/y in cm from an origin only phones hold);
  a per-board FTM offset and Calibrate; a Wi-Fi power setting. The page lays the nodes out from the ranges, with
  locks, turn and flip, GPS and satellite view, and draws the devices heard among them. Tested on the four bench
  buttons, 2026-12-08 to 12-18 (bench, about 20 m, overnight crash tests).
- **Devices heard, first stage** (`design/trackers.md`, `design/locating.md`): every button scans 1M continuously
  (on and auto-off) for BLE devices (iTags, phones, other buttons) and reports each period every device's hits and
  misses (slot, loudest RSSI, adverts missed while listening; the address once, in a name record); the reports
  reach every button over one link each (copies muted, unmuted when the way changes); a live "Devices heard" table
  and device locating on the page; the scan log in flash (`design/logging.md`). Settings per button: scan, send,
  how often. **Pending (this stage's, postponed until after the merge): tracker enrolment**, the Trackers section
  of `design/trackers.md` ("Next": enrolled and seen lists, Link, Beep, Break, Beep all). Not yet: firmware use of
  the reports.
- **Lines (tug-of-war, forge-a-path):** a team can take a button only next to one it owns or at its end, with
  retake and advance times on the network clock; formed from the page or by holding several buttons to the reset.
  See `design/lines-timeline.md`.
- **Network time:** 64-bit, forward-only, carried across deep sleep and every reset but a power-on by the LP timer.
  "Identify all" starts at network time + 1 s, so how together they flash shows how well the clocks agree.
- **Button-to-button network over BLE** (stages 1–4 of `design/ble-network.md`): Coded PHY (S=8) links between
  buttons and to phones, with legacy adverts kept for Chrome; network time; hot, slow and config streams with
  suppression and summaries; commands from any admin, delivered in order exactly once, with expiry and page
  failover. It replaced the advert-only mesh first planned here, and 802.15.4 wasn't needed.
- **Sounds:** an FM synth with a medieval set (the default) and a sci-fi set; a PC renderer
  (`tools/render_sounds.c`) to listen to them. See `design/audio.md`.
- **Power lifecycle** (see `design/power-lifecycle.md`):
  - states: on, auto-off (dark, still in the game and network), peek, off (legacy adverts every 2–2.5 s, phones
    only), and deep sleeps for shipping, low, dead and overdischarge; the game state kept across all of them;
  - battery levels from an open-circuit-voltage estimate (not instantaneous readings): low < 3.5 V, dead
    < 3.3 V, overdischarge cut-out < 3.1 V (not 3.0 V as first planned);
  - off for 8 days goes to the low sleep (a press peeks), in place of "a week idle below 3.5 V";
  - the brown-out detector stays at the IDF default (2.51 V), not SEL_3: a high level only turns load dips into
    reboot loops, and the firmware does the cut-out;
  - BOOT: hold 3 s to power off, 8 s for default settings;
  - a wake log and wake counts in the page's Advanced.
- **Page:** the overview shows every button's battery (the "battery list" idea), the game bar plays a sound
  (the whistle by default) on every button, game pause and resume, phones connected per button.
- **Stage 1, BLE control page:**
  - modes (teams only / one timer / two timers), count up or down, hidden numbers;
  - hold time, colours, start team, and tap-to-pick-team;
  - identify, battery, set owner, lock, sounds, live time adjust;
  - wall clock, and all-buttons commands (resume, pause, identify, sound, power off, copy settings).
- **Volume and LED brightness settings,** because full volume browns out on USB-only power (volume now defaults
  to 80 %, LEDs to 50 %).
- **Reboot counter and last reset reason** in the page, so brown-outs show up.
- **Power modes (on / peek / off), first version:** light sleep when idle, amp and PDM off between sounds, idle
  dim, auto off, slow BLE while off, hourly battery checks, and low-battery deep sleep levels.

## Next stages

0. **Tracker enrolment** (pending from the devices-heard stage, postponed until after the map merges): the Trackers
   section of `design/trackers.md`, "Next".
1. **Timeline / audit log** (stage 3 of `design/lines-timeline.md`, which replaces the first plan here):
   - every button logs every button's events in a flash ring (6-byte records, with base records carrying the
     full network time), so any one button can give the whole night;
   - a page catches up from the button it's connected to, plus a "log tail" item for missed changes;
   - a row per button with time across, a who's-winning strip, a summary table, zoom;
   - 64-bit time agreed through the HELLO high word, so every button's records share one time base;
   - still wanted from the first plan: which admin sent each command, a download (CSV/JSON), and a changes list
     on the page (not announced on the button, since balance tweaks should stay quiet);
   - **rewind (seek while paused), for a medical pause:** a medical pause is a game-balance thing, not a safety
     one: it lets people deal with it without their side losing while they're away, and nobody wants to be on
     their phone when it comes up. So while paused, seek back and forth to a network-wide game state, then
     resume from that state, now: owners, the clocks (up or down), vulnerability, and possibly modes too, in
     case someone changed something by accident during the pause. Once resumed, anything that happened "in the
     future" of the chosen point is ignored. It doesn't touch network time, and probably not the timeline,
     which still shows what really happened. A local stop (only the players near one button) could leave
     inconsistent states, so that one is probably just the normal pause and edit tools.
2. **Power, part 2:**
   - measure the real currents in each state, then tune;
   - storage-charge management on USB (below);
   - the charge-hold rework;
   - a network-wide idle rule, and a shrinking network in auto-off for multi-day events (see
     `design/power-lifecycle.md`);
   - the awake LED: a hardware approach;
   - **awake-time guard:** if the button has spent more than some total time awake (out of light sleep) since
     its last battery reading, take one early. It shouldn't happen, so it's a just-in-case guard; the awake time
     and what kept it awake would also be worth logging, for diagnostics;
   - **safe mode:** a reset-loop detector (N abnormal resets of any cause within X min goes to the low battery's
     deep sleep with nothing started, until a tap; it would also cover the low-battery lock-ups seen earlier),
     and the LP watchdog as a backstop for a main loop that's blocked rather than spinning (the task watchdog
     only catches spins): fed every loop pass, a long timeout before switched-off's hour-long waits and a short
     one otherwise, off before deep sleep;
   - **battery levels as durable states:** low and dead with transition rules, as overdischarge has, not only a
     level worked out from the latest estimate (now only overdischarge is latched, and a reset starts at normal
     until the next reading). For example, a sag at start-up that reads low, with the cell reading fine a few
     seconds later;
   - **dead without regular wakes** (to think through first): dead could stop its hourly checks and only read
     when a press or USB wakes it, as overdischarge never reads the cell. It interacts with the overdischarge
     entry run (which counts dead's readings) and with the charge hold on USB.
3. **Audio:** 24 kHz output; the win and peek sounds wait until the button is properly on; a sound bank (several
   ADPCM clips) for recorded horns, music or voice lines; calls for more than two teams.
4. **Game clock in the page** (the wall clock and an all-buttons whistle exist):
   - round start and end, and a whistle gap (usually 5 min) with a countdown beside the wall clock;
   - optionally play the whistle on all buttons at each gap;
   - score a point per whistle for whoever owns each team-only button;
   - scores hidden from players by default;
   - **the buttons as the game's timing whistles:** sometimes the admins change the game timing ad hoc, but
     sometimes it's a consistent timing, and then the buttons can just run the whistles (the page could also
     play sounds on a timer for it);
   - **button logic tied to the whistles,** either from that consistent timing or from an admin's press at each
     whistle: for example in a line, whoever owns a button at the whistle advances, instead of "30 s since it
     became vulnerable". Running the whistles also answers how advancing would know when the whistle is.
5. **The map** (out of scope for now; button GPS stamped from the phone is the likely start).
6. **A quieter network:** a "quiet once settled" setting, and "known buttons" that stop scanning once every known
   id is fresh. See `design/ble-network.md`. Also, mainly for many buttons together:
   - **BLE TX power and coding as settings.** Button links are Coded now (the controller picks S=2 or S=8;
     phones are moved to S=8). S=2 slots in easily: a different coding preference on the same links, about a
     quarter of S=8's airtime, and Coded receivers take either. 1M or 2M links would be a bigger change, because
     buttons find each other only by Coded adverts: moving a link to 1M or 2M after it connects is simple, but a
     whole network on 1M would need finding and connecting on 1M too.
   - **How links are made, so every button gets on somewhere** (getting everyone on matters more than fewer
     hops): now a button connects out to any button it hears until it has 7 button links, still advertises on
     Coded until all 9 connections are used (so incoming buttons can take the 2 phone slots), and at 9 stops
     advertising, so a 10th or 11th in a room of mutually linked buttons couldn't join. There's no "help, I'm
     alone" request and nothing drops a link to make room. Ideas: a well-linked button stops connecting out at
     about 4 but keeps accepting; a slow churn that drops the most redundant links (both ends reachable another
     way) to make room for the loneliest; a lonely button could say so in its advert, so a full one frees a slot.
     More links can still mean fewer hops across the whole network, even if more of them run at S=8 and high
     power.
   - **Negotiating after connecting,** rather than a flag in the advert: "your links are the same as mine and we're
     both nearly full, let's drop this one to make room" or "you're the only one I can see, please keep me". Not
     an issue until there are more than 6 or 7 buttons. Every button keeps room for at least one phone most of the
     time; a phone can say "I'm a phone, don't drop me", and a well-connected button asks for less.
   - **Airtime, to keep time spare for scanning trackers:** an idle link still sends a packet each way every
     connection event, and S=8 with a big payload hurts most.
     - Done: peripheral latency 1 on button links (the peripheral answers every other event when it has nothing
       to send, and can send on any event).
     - Done: each link knows what's at the other end from its network hello (button or phone), not from who
       connected to whom, so button and phone links can be run differently. Phone links stay on S=8 (phones move
       about, and a browser may not like much renegotiating); only button links would change PHY.
     - Higher TX power with short (fast-PHY) packets reaches as far as low power on slow ones, with less radio
       time, which leaves more for scanning: so power and PHY go together.
     - Finding and connecting stay on Coded. Per link, move to S=2, 1M or 2M when the RSSI doesn't need Coded and
       there are good links to others, but balance how many links are short, so a button doesn't get stranded
       on 2M by moving or a crowd (a 2M link that fades can't be stepped down; it drops and reconnects through
       the Coded adverts). Step down early on a falling RSSI or missed events.
     - Rely on our own freshness (3 s) more than a short supervision timeout: a working link will usually catch
       a packet while a new one is sought.
     - Latency makes links asymmetric (peripheral to central is fast, central to peripheral waits for the
       peripheral to listen), so the central and peripheral directions could be chosen to keep the total latency
       low where several paths exist.
     - A "there's news" bit, or a digest or version, in the advert, so a button busy scanning sees the mismatch
       and gives its links more time.
   - **Mobile buttons:** maybe solved by scanning harder when this button has recently seen a large network but
     has few direct links, especially just after dropping links (and most of all with no links while it knows a
     network is around).
   - **Other boards as nodes:** ESP32-C6 devkits or Seeed boards running the same firmware could join the network
     the same way, without the button's clocks, lights and owner. A Seeed board also needs its RF switch pins set.
   - **How data spreads now** (for reference): not a shortest-path tree. Each item goes over every link except
     to a neighbour that has a fresh direct link to the item's origin (the suppression rule), and summaries fill
     any gaps. The relay tree in `design/ble-network.md` picks exactly one path, but isn't built: still to be
     tried with a large number of devices.
7. **Player proximity, shadow mode only:** per-button counts first, then tags and teams; log nearby BLE devices
   for post-game review, and never drive game mechanics from it until it's proven. See the notes below and
   `design/ble-network.md`.

**Parked:** Wi-Fi and remote access. iPhones work through Bluefy (tested 2026-11-26: it connects on 1M PHY at a
30 ms interval); the other options are in `design/wifi.md`.

## Power: still open from the first design

- **Brown-outs at the auto-off flash (2026-12-20, after the map merges):** 059A had 230 brown-out restarts from 12-13 to
  12-20, nearly all in auto-off on battery, most within about 2 s of the 20 s display flash (PWR_EN up); none on USB
  (`%USERPROFILE%\button\bench\analysis\restarts`). A test the user suggested: the current with everything off,
  PWR_EN on against PWR_EN cut. The user suspects the radio being in use as PWR_EN closes (VSYS and VBAT sharing
  charge, and the 3V3 caps not riding it out under radio load); not checked.
- **Storage charge on USB:**
  - Charge normally to 4.2 V.
  - After 8 days continuously on charge, stay awake with PWR_EN low, so the cell only gets the body-diode trickle and sits well below the charger. Let it drift down to about 4.0 V.
  - Check hourly, and briefly re-enable charging to keep it at 3.8 V or more.
  - Caveat: with USB present and PWR_EN low, VSYS reads the charger, not the cell. Measuring the cell needs PWR_EN high and a moment to settle, or a hardware change (JP1).
- **Context:** games are weekly. Forgotten buttons, especially ones left full on a charger, should drift to storage charge.
- **Taps:** nobody remembers tap codes, so they stay few: 1 or 2 taps then hold to capture for a team, 3 for the
  battery, 4 for the line, and 1, 2 or 5+ to clear the display. A tap menu (an alternating-face sequence) is
  sketched in `design/wifi.md`, only if Wi-Fi is ever built.

## Player proximity notes

- **Rotating addresses:**
  - Phones use resolvable private addresses that rotate about every 15 minutes (iOS and Android both default to around 15 min). They don't rotate on every advert.
  - So "seen at respawn, then minutes later at an objective" can often link within one address period, but it breaks at each rotation.
- **Phones mostly don't advertise when idle.** What you hear is:
  - iPhones' Apple Continuity / Find My frames, whose payloads also rotate;
  - watches and earbuds;
  - fitness bands;
  - Android only when an app or feature is advertising.
- **Device names are almost never in BLE adverts.** The name is in the classic Bluetooth inquiry or the GATT device name, which needs a connection. So names won't work passively.
- **Team affiliation can't be inferred** from random devices. Realistic options:
  - a cheap beacon per player or per team (tags with fixed IDs);
  - a tiny web/app advertiser that players opt into;
  - devices "seen at team X's respawn" being tagged X for the next N minutes (heuristic; fine for shadow logging).
- Start with raw logging (address, RSSI, time, manufacturer-data type) at the respawn buttons and an objective, then look at the data after a game.
- **What's needed close in:** only "under 1 m" (holding the flag, or guarding the objective) from "over 5 m"
  (fighting to get to it), with the tracker just in a pocket, even with the body between the tracker and the
  button.
  - **BLE RSSI:** free space gives about 14 dB between 1 m and 5 m, but a body in the way can cost as much or
    more, so a blocked 1 m can look like a clear 5 m. Worth measuring: the peak of a few seconds of readings
    (the least faded), several trackers per player taking the strongest, and both cases (1 m blocked, 5 m clear)
    on the field. Shielding (metal armour too) only takes signal away, so one strong reading (around −30 dBm)
    reliably means close, but a weak one proves nothing. So "someone's here, don't let anyone capture" can work,
    but a contested point won't always be seen. Mounting the tracker in a known spot (on a flag away from the
    hands, or worn a set way by a boss) avoids calibrating each player.
  - **Magnetic (low-frequency) field:** a near-field dipole falls with the cube of the distance (125 times from
    1 m to 5 m), and bodies don't block it. Car keyless entry works this way: a 125 kHz coil on the car, a 3-axis
    LF wake-up receiver (such as the AS3933) in the fob in a pocket, and the answer over radio. It would need new
    hardware on both sides.
  - **IR, for some things only:** a special boss monster with 38 kHz IR in its eyes (or placed around it),
    picked up by a TSOP38238 on the button, or the same on a flag. Not for every player: even a sash would be
    messy. Several receivers can face different ways on one line: their outputs are active low with internal
    pull-ups, so in parallel any one that hears it pulls the line low. The sender must send bursts (a code),
    not a steady carrier, which the receivers' gain control would suppress.

## Fixes wanted

- **Holding to power off must not form a line.** Holding several buttons together past the reset point and on
  to power-off formed a line (and turned them off). Wanted:
  - holding into the hold/off stage and letting go before power-off completes still forms the line (all the
    colours as now);
  - a button still held when power-off completes is out of the line: only the ones that let go form it, with no
    missing members;
  - turning off says goodbye to the network, so the others drop it;
  - for the first 10 s after forming, check for missing members: any button that doesn't report the formation
    complete (an acknowledgement, or the line's state version) is dropped.
- **Power rules for boards that can't wake from deep sleep** (XIAO, DevKits: no lid on an LP pad, no USB sense, no
  battery reading). For now factory off turns them off, still in the network, as a button with a good battery is;
  the rest of the off, shipping, low and dead rules are still to be sorted out for them.
- **Tools per board type:** Upload All and the watchers write one env's image to every Espressif port, and dumpall
  reads b43's 8 MB offsets. They need to write the right image to each board type (builds of each env) and dump by
  each board's layout; other tools probably too. For now other boards are flashed one at a time.

## Smaller ideas

- **Auto-off without the display flash every 20 s**, as a setting (the user, 2026-12-31): not worth a settings change by
  itself; do it with the next one. Noted by `CONFIG_VERSION` in `src/config.h`.
- **Admin interference:** a hardcoded game PIN only if cheating becomes a problem. A PIN set from the page could lock one admin out by another. The audit log covers "you will be caught".
- **Remember paired buttons** (`navigator.bluetooth.getDevices()`, where Chrome supports it) and reconnect on page load.
- **The speaker is good enough for music and voice:** voice lines for capture ("Purple has taken the gate") or lore cues from the audio partition.
- **Pedals:** foot-switch capture for objectives that need hands free (they're wired and logged, not used yet).
- **Music in sync across buttons** (stereo or a spread-out soundscape): "play" and "identify" for all buttons now
  start their sound at a network time, aligned to the sample (each block's playout time is known from the DMA).
  What's left is how well the network clocks agree: ping round-trip sync for network time.
- **Props:** contacts or a potentiometer on a flag or quest item, or servos, driving a button.
  - **Input:** a physical flag on an axis with a potentiometer. The pedal pins (IO0, IO1) are ADC1 channels
    0 and 1 on the C6, but JPED1/2 carry only the signal and GND: a pot needs 3V3 wired from elsewhere, or
    it's used as a variable resistor against the internal pull-up (nonlinear).
  - **Output:** a servo to flip a flag up and down (PWM from a spare pin; it needs VSYS wired out, and its
    current peaks can brown out USB-only power).
- **Capture by holding two or more points at once:** the same mechanism as holding several together to form
  a line (each sees the others holding in their hot items, and resets within ±1 s of each other count).
- **A mobile button on a carried flag** (a button, or an ESP like it). A "mobile" setting could make its links
  change faster: scan more often, a shorter supervision timeout on its links, and a slot kept free for it on
  the fixed buttons. Now a link that fades out lasts up to the 20 s supervision timeout, and a new one waits
  for the next scan (every 15 s ±20 % on each side, every 3 s in the first minute).
- **BLE trackers on flags and props,** as well as on players.
- **Vulnerable only with enough nearby:** a button can be taken only when enough resources, flags or trackers
  are near it, or it becomes owned once a threshold is reached.


## OTA
Built 2026-12-25: a BLE update loader and `docs/update.html` (`design/update.md`).


##  iTag ble trackers
who is near what, rssi tracking, logging, map. given to players, attached to flags/resources/bosses. buttons (or seeed esp32c6 devboards, without the button) carried by players/bosses

## different connection rates
rework connection/scanning - more focus on connecting to the legacy endpoint, not just assume phone vs b utton by legacy vs coded, allow connecting on legacy to expand network; but still do occasional coded scans to find longer range (especially if you know another button exists/is running)
rework auto-adapting rates to minimize airtime and keep sufficient range. especially 2M for initial sync catchup of network events for timeline.

## networking
the C6 allows up to 70 connections (NimBLE is set to 9 now), so: a very slow, passive Coded link to everything as
well as a fast, active 2M one with a short interval, so a node never drops out just because the 2M link fades and
can't renegotiate once out of range; always a slot free for an incoming phone (manage connection intervals as
needed); long and short links: full floods are easier if every link is short (everyone along the way hears it for
free, the width of one long pipe rather than several), with occasional shortcuts by topology to keep hops low.
power levels per link and for FTM as settings, eventually, with link quality on the map (RSSI, FTM successes).
networking scan/forming urgency should be based on how well connected it is - a lonely button should scan more, for longer. options for drop network/slow. e.g. if no line and no admins, lower interval. 
manage total connections vs max count. reduce duplication to highly connected nodes. 
allow double-connection to the same node, e.g. a passive s=8 link, plus an active 2M link - so you never fall off the network entirely (adverts might be enough as-is to just re-establish, but an unused s8 with long interval costs little, except max connections, and works instantly to reactivate at next interval; although a long coded scan might work just as well at advert interval rather than connection inteval, but costs establishment time).
use 2M link on top of normal link to catchup spread - likely when first turned on, they are all nearby, AND also they are most out of date. the rest can just stay coded and just a temporary 7.5ms interval 2M phy for catchup.
### network formats review (after the map merges)
a general review of the network frame formats, with an audit of typical airtime: what uses the bytes in practice
(heartbeats were about 40% of an idle button's sent bytes on 2026-12-18). Ideas so far: the frame version implied
by the type; some times as u24; the items' stream byte (always 4, events).
in the same rework, the event-list check sees holes, not just each origin's newest
(`design/notes/event-gap-2026-12-14.md`): a running CRC per origin over its events since its latest snapshot (full
64-bit times, so a high-bits mismatch shows too); the heartbeat digest 8 bits of a hash over those, salted by
the frame's own network time (seconds), so a chance agreement doesn't last; the event summary carries 8 bits per
origin, so it shows whose events differ, and a summary that agrees by chance is followed 30 s later by another.
a hole found asks that origin for an early snapshot: one request taken at a time (many buttons will see the
same hole), let it spread, then another only if still needed.

### drop network
admin button for quiet network. spread the intent, then drop all mesh (non browser) connections. keep advertising occasionally but dont make outgoing (stop scans for network, but keep scanning for trackers, if enabled). one button can then connect in and wake, then that spreads a connecting and waking to advert-only buttons


## holding
bug: naming "hold" vs "owned" (broken again since timeline changes ) - hold is pressing, owned is team color

fix: shouldnt reset from being held unless its released before next stage. ditto it shouldnt pause until its let go (i.e. reset will reset in stopped state, but shutdown will still be ticking, still on the original team when it turns back on)
bug: line forming should always work if presses started together, regardless of the prweceeding hold durations in different modes. when in different modes, they dont count the same duration to reach reset - i.e. compare based on when the hold started, not based on when it reached pause/reset modes


## misc 

at also makes wierd sound on tap after stop
optional freeze time for 30 sec after tap, even uncaptured, contested waits until free - a tap being used to imply an enemy is nearby but unable to properly capture - instead of the trackers

do improve: harder accidental on while off; especially in shipping.; the buttons too easy to press

done-feature: battery log/graph
done-how long does it last, curve frojm previous runs, energy  estimstion from voltage - (6-12h mostly brightness. auto-off 12+h)


bug:pause broke a line, parrtially attached, partlyv independent. 
bug?:paradox spread might have reordered?
improve: capture during looking at line on page dont update - add live color next to dropdown, live retake/advance number, etc - live setting beside editable setting. revert to apply it.

do-improve: dragging buttons reordering in line happens too easily when just trying to scroll the page- ui change, need page scrolling to be stopped for a while or something, or tap to select then drag

bug: line editing broken, failed state cant abolish the line. debug, but also add recovery for abolish and clear/rebuild. usually ok if just wait a moment without touching, but can get stuck, some buttons disagree, and line cant delete
do-improve: batt peek shouldnt mess with ring colors, batt should stay in normal functionality for 2812's and only show displays (line peek shows line color only on the center 2 (led 1&2), and leaves the ring as normal.. possibly dim the ring for clarity) - currently battery % display makes it go green, just dont.
do-improve: when held, highlight more strongly on 7 seg - max bright whenever one is brighter, while pressed
do-feature: setting to allow/disallow paradox in lines. default disallow. paradoxes seem slightly broken as-is (2 captured at once, before the other became invulnerable - first started wins and other rejects mid hold vs started capture will allow capture and disjoint line). 3 setting values: A=allow if started pressing while valid (current behaviour); B=allow if captured before heard about other completing capture(disapointed sound when heard about other completing); C=if you hear about another mid-capture that would complete before you, play your capture sound more slowly, then either capture or reject when you learn their result. A is current behaviour. most satifying but easiest paradox. B prevents most paradox, latency dependent. C is latency hiding, avoids any paradox (<3sec latency) but makes sound play slower until the other resolves
improve: maybe ditch hold to pause, or default longer, closer to reset, both longer holds. player pause not needed now timline rewind exists
do-improve: adjacent capture in line should prevent auto-off, and should wake. - if this ones state becomes vulnerable, wake to normal mode
do-improve/check: invulnerable counters for advance/retake should also prevent auto-off during last 61 sec, like normal counters - i.e. our own advance/retake time about to expire, should keep us awake
improve: sound priorities - capture sound vs dings, especially on line, should be consistent. prefer win fanfare, then capture sound, then completion ding (vuln/invuln), then countdown ding. also on count-up mode near 10:00 and after won inconsistencies. when holding when capture ineligible, the beeps stagger/sounds disable mid way, when the led reaches 6 oclock theres a beep missing/muted
test: external led string matches team/ring
done-able to have more than 255 minutes on time. should be up to 24 hours at least
improve:better defaults, and more selective about what press and hold reset actually resets
optimize:when dropping excess mesh links, prefer links to line neibours, they matter soonest
more actions in all - reset basic game modes, line, etc; all on work better - spread wake through legacy; move sound to the all buttons expando
feature: more global actions: set all durations from overview; assign team and start all at once (if assigned a team). more of the advanced actions able to "all", like reset. split simple/advanced overview, e.g. usb voltage display (although that moved to battery graph). expandable menu or something on the overview, instead of scrolling down and back. better management of the 'each button' stuff, when most of the time i just click copy to all anyway.
do-feature: better identification of a connected button (active/passive), in the each button list, not just the overview
done-tidy up text blocks/tips when needed, otherwise use less space
reorganise page - tabs/panels? groups? fixed non scrollking block to find relevant block? goto top?
done-fix get everything/ should get everything
if auto off wont sleep with a timer running, what about infinite count up? "dont sleep with a finite timer running"?

phone tracking by IRK (bluefy, chrome if android keeps advertising; or by being a ble hid if people want that)
end-of-game tag collecting - connect to all, and they beep before taken away
esp32 c6 suppoert 70 ble links. allow more. (trackers, but also allow slow passive coded, and fast active 2M, without worrying about full disconnection if the link drops)
button split settings into settings/advanced
for tracker enrollment - record if each device is expected to beep when disconnected. with link loss service, we can choose; but without it, i might destroy the buzzer on some, e.g. we give that one to the boss, and we regularly connect so we force it into fast advertising, but we need to know which ones are ok to do that.
different set of sleep timeouts for low battery - e.g. in low, give a max time to half/dim/auto-off/full off; otherwise a button sitting on a shelf running with long timeouts ends up left at very low battery, rather than stopping at 30%. rephrase idle time configs in terms of duration at each stage (allow 0), so even a battery level shifting still gives min X minutes at each level, not just discovering its exceeded and instant off
more persistent battery level behaviours - like a hysteresis, but use modes, more like a phone or a laptop?
done-add usb voltage optional to battery graph (light/dark in each color; and also make colors more consistent/persistent)
legacy connections for network - able to spread a connection and an awaken through each other, and establish through legacy (allowing much less frequent coded adverts, and rarely needing a scan. only lonely buttons coded scan often, everyone else very rare - on startup, and once a minute. but still advertise, other buttons can connect in)

voices for more actions, not just music/sounds. maybe a "let go" / warning / "pausing" while a press that can't capture is held on: nothing sounds or fills then on purpose, but players think it didn't work and keep re-pressing (pausing a line may not make sense anyway). clearer menu navigation (maybe 4 taps to menu, and everything else 4tap-and-hold. e.g. need a way for simultaneous hold at 2 buttons to avoid resetting the nodes)

done-rssi-based and distances on the map
wip-done(?branch? setting? where did it go? built around 2026-12-24)-an option to display distance to the nearest mobile node onscreen
timings for scanning vs ftm as configs
make ftm/advert scanning being disabled to be more noticable when looking at the map

ble mesh rssi, ftm link distances, link connectivity/error, data rate, etc, other map display modes for between nodes

do-clearer lines letters and hues -  A, b, c, d, E, F, G ,h , i, J, L, n, o, P, Q, r, t, U (im thinking small is v, but dont use both here), Y. maybe double stack with 2-color pairings, like red/blue (which is unique, no blue/red exists); possibly pastel vs vibrant; although dim vs bright means needs to always show line colors at fixed max bright regardless of setting. - more and better colors for lines, and line letters not line numbers

if ble phone tracking doesnt work, theres much more efficient network/logging system for a pre-spread fixed enrollment. (logging swaps from aiming at 'whats available' and system design choices, to instead be more like replay of a game; so the logs need to match the map input to re-show it on the map)

125 ms loop timing for more sleep
moving off behavfiour tracking to the LP core, avoid waking up (can overdischarge use lp, avoid the penalty of the wake - theres no lp adc)
voice lines at least for let go 'pausing', 'resetting', etc before reaching an admin menu

button presses top/bottom/top/bottom for admin menu, rather than long hold
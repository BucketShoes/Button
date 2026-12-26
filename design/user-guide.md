# Capture button: user guide

How the button and the control page behave, in detail. The [README](../README.md) has the overview.

- [Control page](#control-page-web-bluetooth)
- [Behaviour](#behaviour)
- [Power](#power)

## Control page (Web Bluetooth)

[index.html](../docs/index.html) is published by GitHub Pages at
<https://bucketshoes.github.io/Button/>. Open it in Chrome (Android, or Chrome/Edge on a computer) and
press **Connect to a node**. You can connect to several. With no hardware, add `?demo` to the address for five simulated buttons
(<https://bucketshoes.github.io/Button/?demo>).

- **Install it as an app** (optional): use the **Install as an app** link at the bottom of the page, or Chrome's menu
  (**Add to Home screen** on Android, **Install** on a computer). The page doesn't pop up an install offer by itself.
  It then opens full-screen from its own icon. Installed or not, it also works with no internet once it has been opened
  once, which helps at game sites with no reception. With a connection it always loads the newest version.
- **iPhone:** no iPhone browser has Web Bluetooth (they're all Safari underneath, including Chrome), so the page
  can't connect from them, installed or not. The Bluefy browser app (in the App Store) does work: open the page's
  address in it.

- **Keep screen on** (at the bottom of the page, on by default): stops the phone locking while the page is in front, so a ref can glance at it mid-game. Chrome allows it straight away; a browser that wants a tap first gets one from the next tap anywhere on the page. Next to it, "(on)" means it is working. Untick it to save battery; the choice is remembered.
- **Game bar** (top): pause and resume the whole game, and play a sound (whistle by default) on every button. Game resume undoes the game pause: each button goes back to exactly what it was doing, so a button that was paused or uncaptured stays that way.
- **Icons in the top bar:** links to the overview, the map and the timeline, then one to each node's panel: a short form of its name over the count that's ticking on it (its owner's clock; in a line, the sooner of the waits until a team can take it), in its owner's colour, faint while it isn't heard. While someone holds it, it fills clockwise in the colour of the team taking it. They appear once a node is connected.
- **Overview:** one row per button, sized so about 5 fit on a phone screen. Name and battery on the left, then a box per team (team names once at the top of each column):
  - thick border in the team colour, filled for the owner;
  - underlined time while that clock is ticking, blinking on a win. In one-timer mode the shared clock shows in the owner's box only, and the other box is empty;
  - a small pie fills while someone holds the lid, in the box of the team about to capture;
  - tap a row to jump to that button's panel.
- **Each node** gets its own panel below. A Bluetooth mark beside the name means this page is connected to it: filled for the active link, an outline for a passive one, amber while reconnecting.

- **Controls:** start, pause, reset, identify (displays and ring flash with beeps for 3 s), battery, and power off.
- **Owner:** set the owner (uncaptured / team 1 / team 2).
- **Reboot** (in settings), for when something is stuck. Settings are kept; the game state is lost. It first drops off USB for 3 s, as if unplugged, so a computer that gave up on its port finds it again.
- **Sounds:** play any of the button's sounds, or stop them.
- **Clocks:** live clocks (one shared clock in one-timer mode), −1 min / −10 s, +1 min / +10 s, or set an exact time (m:ss), even while running.
- **Settings (saved on the button):**
  - name and mode (teams only / one timer / two timers / distance);
  - count down or up, and whether the numbers show on the displays;
  - durations (one in one-timer mode), the owner after reset, the first capture (random / team 1 / team 2), the hold time, the team colours, the volume and the LED brightness;
  - scanning for devices, sending them to the network and how often, ranging for the map, the Wi-Fi power (8.5 dBm by default), this board's FTM offset (kept through Defaults and not copied), "Power rails held on" (on by default from 2026-12-20: the rails stay on while on or auto-off, as on USB, instead of switching on for each auto-off display flash; costs a little current. A workaround for an intermittent inrush glitch, worse when the radio draws more at once, and expected to be temporary: see `design/plans.md`, "Power: still open"), and "Stay awake while on" (off by default: keeps it out of light sleep on a battery too, a workaround from a light-sleep hang during development; a crash with it off turns it on);
  - "Copy to all" sends the settings to every connected button, keeping each name.
- **Global actions** (under the overview, with how many nodes are in the network): start, pause or reset every node's game (as each one's own Start, Pause and Reset); play or stop a sound on every button (a second after you press Play, on every button together, to the sample), and identify, power on and power off all of them at once.
- **Radio schedule** (inside Map; one for the whole network): FTM ranging one way, both ways or auto (both ways while that window is 1.6 s or shorter); the **Tracker period length** (how long one period of listening for trackers lasts, not the spacing between them; e.g. 3.55 s: each is one scan report and one scan-log record, on every node at once); **Tracker periods per window** (the tracker scan before each FTM window); **Mesh scan every** (the 0.6 s scan for other nodes once every this many windows; blank: as many as keep a cycle within 15 s) and its **phase** (Insert: time of its own; FTM: in place of a window; Tracker: during a tracker scan). Save puts it on one node; it reaches the others by itself, and each takes it on at once, the newest change on any of them winning. Defaults and Copy to all keep it. The line under it says what that makes the windows and cycles with the buttons now ranging.
- **Timeline** (under the overview; see also **Rewind** below): a row per button, time across, with a key under it for the colours and marks (bars in the owner's colour, hatched while stopped, cross-hatched while game-paused; triangles for captures, diamonds for admin changes, ★ a win, ↶ a rewind, R a reset, ⚙ a settings change, L a line change, a dashed line for a restart; the lid presses as short lines under each row). The strip on top shows how many buttons each team owns. It opens on tonight (everything since the last two hours with nothing happening, and at least an hour); **1 min**, **10 min** and **1 h** zoom to that much across (on the moment picked, if there is one), − and + zoom out and in, **All** shows everything kept. Tap a moment to see every button's owner and clocks then; **Round starts here** and **Round ends here** mark a round (shaded behind the bars) and give a table of time owned per team (while running), captures, owner changes and the longest time one team owned it without a change, per button and per team. **Event list** has every event in words (with which page made an admin change). Every button keeps every button's events, so the button you're connected to gives the whole game, including buttons out of range. Events come in live while the page is open, the current state first; older ones the button holds (about two days) follow by themselves, newest first (tonight's first), with how far back it's got by the event count, and after a gap the page gets what it missed. They're kept on the phone until **Clear** (after which it gets everything the button holds again); **Export** in the event list saves them to a file, and **Import** adds a file's back in. Scrolling goes back to the first event kept; the top line says how much is shown and which day is in the middle.
- **Rewind** (for a game that was in effect stopped, such as a medical stop, but nobody pressed pause): tap the moment play stopped on the timeline, fine-tune it with **◀ event** / **event ▶** (the event before or after) and the step buttons (their size follows the zoom: at 10 min across, 10 s and 1 min), and press **Rewind to here…**. After a yes it pauses the game and puts every button back as it was then: owner, clocks (a win since is undone), line lockouts, and whether it runs again. It stays paused; press **Resume game** when play starts again. The timeline keeps what really happened and shows the rewind (↶). It can go back to any moment: across a reset it just sets the game back; across a settings change it also puts back the mode and whether the clocks count up (other settings, such as colours, stay as they are). Across a line change it puts the lines back as they were too.
- **Reboots:** the panel shows how many times the button restarted since power-on, why it last did (for example brown-out) and how long ago. Wakes from deep sleep (shipping, low battery) don't count. The count is kept in RTC RAM: a reset, a reflash or a brown-out keeps it; only losing all power (the cell and USB both gone) clears it.
- **Wall clock** with seconds in the top corner.
- **Map** (`design/map.md`): the nodes laid out from their Wi-Fi (FTM) distances to each other, with the devices
  they hear among them. Drag a node to lock it where it really is, or make it mobile; Turn, Flip, Fit, Save layout,
  Free all, the phone's location and a satellite view. Calibrate, with the nodes in a pile, works out each board's
  own FTM offset. **Between nodes** chooses what the lines between them show: the range measured (and the distance
  that fits, where that's something else), how many ranging tries got an answer, or the BLE links' signal and PHY. With a node
  selected, only its own lines are labelled. The buttons' tooltips say the rest.
- **Devices heard** (inside Map; `design/trackers.md`, `design/locating.md`): every BLE device the buttons hear (trackers,
  phones, other buttons), live, with which buttons hear it and how loud; on the map as dots or blobs where they
  probably are.
- **Scan log** (`design/logging.md`): each button's own log of what it heard, second by second, its FTM ranges and
  links, downloaded from the page; Erase starts it again (before a game).

The protocol is in [ble-protocol.md](ble-protocol.md).

## Behaviour

- **Modes:**
  - **Teams only:** the ring shows who owns the button. There are no clocks: the owner's display shows dashes ("--:--") with the same colon, highlight and hold cues as a clock, and the other display is blank.
  - **One timer:** one shared clock, which runs whichever team owns the button. Whoever owns it when the clock runs out wins. It shows only on the owner's display, and the other display is blank, so it reads as one clock that belongs to them. While uncaptured it shows on one display only, neither lit: the team the next press goes for (the first display when that's random).
  - **Two timers:** a reverse chess clock; the owner's clock runs.
  - **Distance:** for checking FTM ranging. Captures, the ring and the display highlights are as teams only, in a line too, but both displays show this button's own FTM distances from its latest session to each node (it the initiator, less both nodes' FTM offsets): "12:34" is 12.34 m, "1234" is 1234 m from 100 m, "--:--" no valid distance (the session failed, or none in the last 30 s). In a line: the previous button on display 1 and the next on display 2, wrapping at the ends. Otherwise the nearest on display 1 and the second nearest on display 2. The team LED by each display shows how many of that session's 8 readings were valid: off (0), red, orange, yellow, green, cyan, blue, violet, white (8). After each ranging window both displays go dark for 80 ms, to show when it happened.
  - **"Own" and "hold":** a team *owns* the button (it's in their control); a player *holds* the lid (pressing it).
- **Clocks:** count down (win at 0:00) or up (win at the duration; a duration of 0 means no limit). Default: two timers counting down from 10:00.
- **Face press:** any of the three switches counts (an OR). The lid counts as pressed until 50 ms after the last contact.
- **Hold**, where H is the hold time (default 3 s):
  - **Up to H:** the ring shows the team about to capture. The first LED is lit at once, and the others wait dim, at the lowest brightness setting. Each comes on in turn with a short smooth fade (0.2 s) at the end of its fifth of the hold, so it's a clear step around the ring, and the capture happens as the 6th comes on. While it builds, the lit LEDs are at least 16 % (8 times the dim ones, so they're clearly apart at any setting) and the team LEDs light as bright as the ring; it goes back to the set brightness once captured. The build-up sound is made for the hold time, so it lasts exactly until the capture: a rising whoop (sci-fi), or drums accelerating under a climbing horn, ending in a snare roll (medieval). Letting go early puts it back as it was.
  - **At H, capture:** while running it goes to the other team; while paused it resumes with the same team. The ring and displays go dark for 0.1 s, as a "done", then show the new owner as normal while its call plays out. The count towards the pause starts only once the call has finished, at C (H plus the longer of the two teams' calls, so it's the same whichever team captured: about 0.65 s in sci-fi, 1.5 s in medieval), so the call isn't talked over and the next thing is clearly something else.
  - **Uncaptured:** the team is decided the moment the hold starts and shows straight away: the ring fills in its colour and its display lights. Wrong colour? Let go and press again: every press that doesn't capture flips the team for the next press. The first press uses the "first capture" setting, which is random by default.
  - **C to C+4 s:** the ring fills white with a ding each second, then a **pause** at C+4 s (about 8 s with the default hold). The clocks go back to where they were before the hold, and the paused owner is:
    - **was running:** whoever had it before the hold;
    - **was uncaptured:** the team just picked, so a hold to the pause pre-sets the owner at 10:00 (for example at a respawn);
    - **was paused:** the same team: the hold is undone.
  - **C+4 to C+9 s:** doom each second, then a **reset** at C+9 s (about 13 s).
  - **C+9 to C+14 s:** after a second, the displays say "HoLd" "oFF" with a falling tone and the ring drains; at C+14 s (about 18 s) it **powers off**. Let go before that and it stays on, just reset. Held on to power off, the pause and the reset on the way don't count: the game goes back to as it was at the press and keeps running while it's off.
  - **What a hold did** is only final when it's let go: until then the button plays and shows each stage as it goes, and the page shows the stage reached as "not final until let go". The page's timeline shows each hold under its row, with what it did and for how long (a 19 s hold on a 20 s capture is a near miss).
  - **During a game pause** (from the page): a press plays the pause sound and nothing is captured, so a player who hasn't noticed can't change anything. The ring fills slowly white; at H+4 s the button leaves the game pause into a regular pause, owner and clocks unchanged, and works normally from then on (so the page is never required). H+9 s still resets. (Nothing is captured, so there is no call to wait for: C is H here, and after a win.)
  - **After a win**, the fanfare repeats for 20 s. Holding dings every second all the way to the reset (there is no pause to warn about): H silences the fanfare, and H+9 s resets.
- **Idle cues:**
  - **Not held, the button shows only the true state.** A hold let go early snaps straight back, so nobody runs off thinking they captured it.
  - **Uncaptured:** a faint white pulse on the ring (0–10 %, 0.5 Hz), no team colour, and neither display highlighted. The team the next press goes for has one colon dot missing: subtle, for admins.
  - **Paused with an owner:** the ring blinks faintly in their colour, and their display shows a single slow-blinking dot instead of the colon.
- **After reset:** uncaptured, or owned by the team set in "after reset". In teams-only mode that team is simply live. With clocks it waits, paused, for Start or a hold.
- **Lines** (tug-of-war, forge-a-path; set up in the page's "Lines" (changes go to the buttons on Save), or by holding several buttons to the reset at once; default settings take a button out of its line):
  - A team can take a button only next to one it owns, or at its end of the line (each end's team, or none, is a setting). Forge-a-path: a button once taken stays taken.
  - Retake (a button just taken can't be taken back) and advance (a button just opened by its neighbour's capture can't be taken yet) are 0 s and 20 s by default (0 is allowed for either), counted while the game runs (a pause holds the count). An owner an admin sets is open at once (no count); saving a line's settings keeps any count that's running. A press on a paused button goes to its own owner, a resume, which is always allowed.
  - **Displays:** nobody can take it: "--:--" on both, dim. Counting down to when a team can: the time on that team's display, the rest as a teams-only button. Once it can be taken it's simply a teams-only button.
  - **Sounds:** a neighbour's capture that opens this button, or starts its count, plays a brief alert here ("dun dun" and a horn, or two beeps in sci-fi); the count running out plays a bell (or a blip).
  - **A press that isn't allowed:** a short low "no" and a red flash, and nothing builds up or captures. Not next to theirs: "nEEd" and the number of the button to take first, for 2 s. Holding on still pauses and resets as usual.
  - **Two next to each other held at once,** each coming from the other (the line's *Both held at once* setting):
    - *Only the first captures* (the default): whichever hold finishes first captures. The other one's build-up slows down until it hears how that one ended: captured, it stops with the let-down sound (the "no" in sci-fi), a red flash and "nEEd"; let go early, it catches up, or captures at once if its time has passed. With nothing heard 3 s after the other should have finished, it captures. Both can only capture if the news takes longer than a hold to arrive.
    - *Stop when the other captures:* the build-up runs as usual, and stops with the let-down when it hears of the other's capture. Both capture if they finish closer together than that takes.
    - *Both can capture:* a hold that could capture when it was pressed always can.
  - **Auto-off:** a neighbour's capture that opens this button, the last minute of a retake or advance count, and the count running out each turn it back on, and count as activity.
  - **Forming without the page:** hold several buttons at once (a stack, pressed together: each pressed within 1.25 s of another) until the reset, and let go. From the pause on they flash the line's colours together; let go after the reset, they become a line, in node-id order, the first half team 1, the rest team 2 (a middle one either), and show "LinE" and their place ("A  3": line A, 3rd; there are 19 letters, each with its own colour or pair of colours, always at full brightness, and a new line avoids the letters in use) for 20 s, with a sweep down the line in its colours. A button whose events reach the others late (out of range for a moment) still joins, on the end of the line in the same line and colour, until the line is confirmed (about 15 s after the reset); after that, add it in the page's Lines. One let go before the reset (or held on to power off) isn't in it. A button held to the reset alone leaves its line. A reset in a line goes back to the team the line gave it; the button's own "after reset" setting is kept for when it leaves. The line is kept in flash, so a button that restarts is still in it. In a line a button is in teams-only mode; leaving puts its own mode back.
  - **Four taps:** "LinE" and its place again for 2 s, the two centre LEDs in the line's colours and the ring as it was, dimmed ("--" when not in a line); on joining it shows for 15 s.
- **Triple tap:** battery ("bAtt" plus a percent for 2 s; the ring carries on as it was). It works in every mode and with the numbers hidden. The latest tap code is what shows; 1, 2 or 5 or more taps put the display back to normal.
- **Power:** see [Power](#power) below.
- **BOOT:**
  - Hold: the displays say "HoLd" "oFF" with a falling tone, and at 3 s it **powers off** (no need to let go).
  - Keep holding to 8 s: restore the default settings (it wakes briefly to play the sound). The page's Defaults does the same, and both also take it out of any line, reset the game and clear the diagnostics (the fault list and wake log), so dump those first if they're wanted.
  - A press while the music clip plays only stops the clip.
- **Volume** and **LEDs** default to 100 %. Volume is in even dB steps (0.4 dB a percent, 100 % = full scale) and goes on to 125 % (+10 dB): past 100 the loudest peaks go into a soft knee above −3 dBFS. Full volume can brown out on USB-only power. The brightness setting dims the displays too. In the medieval set the plain beeps (admin sounds) play 6 dB lower, to sit with the instruments.
- **Brown-out recovery:**
  - The game carries on. The game state is copied to RTC RAM all the time, and a brown-out reset leaves that RAM and the low-power timer running. After a brown-out, crash or watchdog reset, the button comes back with the same owner, clocks and running/paused state, with the clock advanced by the second or so it spent rebooting. A button that was off comes back off. If the RAM didn't survive (the checksum fails), or the power was really lost, it starts fresh as after a reset. A reboot from the page also starts fresh.
  - Volume and brightness start capped (not saved), so the startup sound can't cause another brown-out: volume at 85 % (−6 dB, half amplitude) and LEDs at 82 % (50 % duty). The page shows the capped values, and saving settings from it keeps them. A brown-out bad enough to drop the chip to a power-on reset (more likely on USB alone, with no cell) isn't seen as a brown-out, so it isn't capped.
  - On USB with the battery reading over 90 % (or not read yet), volume is capped at 80 % (−8 dB). With no cell the reading is always full, and a loud sound on the charger alone can drop the chip to a power-on reset, which the brown-out cap above can't catch. Off USB, or once the reading is 90 % or below, there is a cell and the setting applies as it is. Once it has seen that, it assumes the cell stays until the next power-on or brown-out reset (either could mean it ran without one), so a full cell on charge isn't capped. After one, the cap goes by the readings again until it sees a cell again.
  - While BOOT is held, volume is capped at 74 % (−10.4 dB, 30 % amplitude) and LEDs at 69 % (30 % duty). A brown-out with BOOT down restarts into the chip's ROM loader, which only a power cycle leaves.
- **Display brightness:** 1/8 is the GN1650's lowest step. At low settings the highlighted display stays one step above the dim one, so you can still tell them apart.
- **Displays:** the running owner's display is bright, with its colon flashing at 4 Hz. The others are dim (two timers) or blank (one timer, teams only).
- **Countdown:** at 60, 30, 20 and 10..1 s from a win: blips (sci-fi), or a horn at a minute and then bells (medieval). Skipped when the numbers are hidden.
- **Sound sets** (setting "Sounds"): medieval (the default) or sci-fi. They change what players hear: the capture build-up, the capture calls (a trumpet for team 1, a horn for team 2), the countdown and the win fanfare. Pause, reset, power and the other admin sounds stay plain synth beeps in both, so they read as not part of the game. The medieval set is synthesised (FM bells, brass, drums), not recordings. In it the switches make no sound of their own (the three are one lid to players), the build-up grows from silence in its first second, so a tap already says "keep holding", and letting go early gets a sagging horn. `tools/render_sounds.c` renders both sets to WAV files in audio/preview with the firmware's own synth.c and sounds.c, to listen on a PC (the build line is at the top of the file; it needs a host gcc, e.g. WinLibs MinGW-w64).
- **LEDs:**
  - LED1 and LED2 show the team colours at medium brightness.
  - The ring shows the owner.
  - Each switch lights its two nearest ring LEDs white.
  - The external strip (16 assumed) mirrors the ring.
- **Music clip** (optional, see [Building the firmware](../README.md#building-the-firmware)): plays only when started from the page. A face press or BOOT stops it.
- **Serial:** a status line every second plus an event log.

## Power

- **On:**
  - Everything is powered.
  - Between loop passes (20 ms when idle), the CPU light-sleeps, unless "Stay awake while on" is set or USB keeps it awake (below). Scanning for devices keeps the radio receiving nearly all the time, so with it on there's little sleep anyway.
  - The amp and PDM output stop 1 s after the last sound, because a running PDM keeps the chip awake. When they start again, the PDM runs 10 ms before the amp turns on (and when they stop, the amp goes off 20 ms first), so the amp never sees the PDM start or stop. The first sound of an interaction is queued behind exactly 120 ms of silence (`AMP_WAKE_MS` in `src/audio.c`) that plays while the amp starts, so it's a fixed 130 ms late (with the 10 ms above). The amp's datasheet start-up is 165–230 ms, so the very start of that first sound may still be faded. Sounds that start while already awake wait behind up to 30 ms of DMA buffering. Quick follow-ups (taps, holds) aren't delayed. In the last 61 s of a countdown the speaker stays awake.
  - **Idle** means no press and no page command. The times are settings (Advanced, in minutes, 0 = never):
    - After 11 min, every second ring and strip LED goes off (LED1 and LED2 stay).
    - After 31 min, brightness drops to 10 % (or stays lower if it's already set lower).
    - After 61 min, **auto-off** (below).
- **Auto-off:**
  - Dark (PWR_EN low), but still in the game and the network: the clocks keep running, and it relays and can be reached exactly as when on.
  - A tap, or any command from the page or the network, brings it straight back as if it had stayed on. The tap isn't a game press, and there's no startup test.
  - The ring, strip and displays show the state for 1.5 s every 20 s (at the set brightness, all the LEDs, both displays), for anyone too far away to tap it. After a win the ring blinks on-off-on-off-on in it, so it reads as already won. The battery is read then too.
  - A countdown running on it brings it back for its last 5 min (at 5:05), and a win brings it back too.
  - After 121 min idle it turns off, unless a countdown is running on it. Any other clock runs on while it's off (see Off).
- **Turning it off:**
  - Hold the lid for about 18 s (hold + 14 s, plus the capture call if the hold captured), hold BOOT for 3 s, use the page's Power off (the page then lets go of its link to that button), or let auto-off run out.
  - Turned off by someone, the clocks pause; a teams-only owner stays. Off by itself after an idle time, or a peek ending, they run on. The game is saved to flash as well.
- **The power choice:** on, off or shipping, whichever was last chosen, is saved in flash.
  - Any reset (USB, a crash, the cell swapped) comes back to it. A new firmware image comes up on, so a flash shows the startup test.
  - Only a press, a hold or a page command changes it. Nothing else turns the button on or takes it out of shipping. Auto-off and a dead battery don't change it.
- **The game state:** kept in RTC RAM, which survives deep sleep and every reset but a power-on, with the LP timer for the time away (a clock that ran out meanwhile wins). Every shutdown also writes it to flash. After a power-on (the cell swapped) it comes back from flash with the clocks paused. A reboot from the page starts fresh.
- **Off:**
  - PWR_EN is low, so only the ESP is powered, and it light-sleeps.
  - A clock that was running when it went off by itself runs on. If it runs out meanwhile that's the win, logged at its time, with no alarm: it shows who won when it's next turned on.
  - BLE keeps advertising slowly (legacy only, every 2–2.5 s), so the page can connect and power it on, or identify it.
  - It checks the battery hourly, briefly powering VSYS to read it.
  - BLE only runs for 8 days; then it goes to deep sleep (a 3 s hold peeks, as before).
- **Shipping** (the page's Shipping button):
  - Deep sleep with BLE off and everything unpowered, on battery or USB.
  - A lid press wakes it, and so does USB appearing or going (BOOT can't: IO9 isn't an LP pin).
  - **Turning it on:** hold the lid for 5 s, plugged in or not. It stays dark until then and shows "LEt gO". Let go within 3 s, then tap three times as it counts "tAP 3", "tAP 2", "tAP 1", each within 2 s. Anything else and it's dark again: a weight on it lights it for 3 s once, and not again until it's let go; tapping or rattling never lights it.
  - It sleeps through nearly all of that hold. A hold let go too soon makes it ignore the lid until 5 s after it began; if it's being pressed again by then, the 5 s count from that moment.
  - USB appearing peeks (the battery, for 6 s), then it goes back to shipping; USB going just sleeps again. Taps in that peek don't turn it on: a press ends it and starts the 5 s hold.
- **Peek:**
  - Holding the lid for 3 s while off shows the battery for about 6 s. It's dark until then, so a bump or a tap does nothing.
  - It turns on only on a clear intent, so a bump doesn't wake it: let go, then either hold it again for 3 s (the ring fills white, and the peek lasts as long as the hold) or tap three times during the peek. The hold that woke it doesn't count, and doesn't keep it lit.
  - Otherwise it goes back to off, or shipping.
- **Battery levels** (on USB too). The battery figure is an estimate of the open-circuit voltage: the highest recent reading, falling at most 30 mV a minute under load, so it stays near the highest reading of the last minute or so (a moment with the LEDs, speaker and radio quiet) but follows a real fall within minutes, or up to 100 mV a minute while the one-minute loaded average is more than 150 mV below it (small cells). A one-minute average of the loaded reading below 3.0 V also counts as dead.
  - **Low, below 3.5 V:** on works as usual, with the battery shown for 0.9 s (and a beep) every 30 s, but never within 10 s of any other sound (so it can't land in a capture call or the fanfare; it waits, and goes only if still low), and auto-off after 11 min idle at most. Off has no BLE (deep sleep, a 3 s hold peeks and it can still be turned on; it checks the cell every 6 h).
  - **Dead, below 3.3 V (0 %):** no radio, speaker or LEDs. On or auto-off goes dark at once ("bAtt Lo" for 3 s at the lowest brightness) into deep sleep. The game is kept, clocks running on the LP timer. It checks the cell hourly, or every minute on USB, and once it's back to low it sleeps as low (off). A press shows "bAtt Lo" again; it won't turn on. Once a reading is back above dead, a 3 s hold peeks as it would from low.
  - **Overdischarge, below 3.15 V:** the cell is unprotected, so this is the cut-out. A reading below it is dead like any other below 3.3 V; overdischarge needs ten rest readings in a row below 3.15 V, each at least 10 s after the last one counted, the last at least 10 min after the first. Every rest reading counts, whatever woke it, so on a shelf (hourly dead checks) that's about ten hours, on USB (a reading a minute) about ten minutes, and sooner if presses wake it. A reading at or above 3.15 V ends the run; a reset, a cell reconnected (the count is kept in flash too) or USB appearing doesn't. Each rest reading averages 256 conversions. Meanwhile a press still shows "bAtt Lo" and USB still wakes it.
    Once in it: deep sleep, PWR_EN never on, no lid, the clocks stop. Without USB only USB appearing wakes it; with USB only a timer does (1 or 15 min), and it goes on to dead once VSYS (the charger's output, with PWR_EN off) reaches 3.9 V.
- **On USB:** USB power (the VBUS rail, read digitally) and USB data (a computer that has enumerated it) are separate. See [`design/power-lifecycle.md`](power-lifecycle.md).
  - USB power is what the sleep decisions use; the battery levels still apply while it's there. In deep sleep the VBUS rail appearing or going wakes it (overdischarge: see above). A power bank turning itself on and off just peeks (from shipping) or does nothing.
  - USB data only matters while it's awake. While on, peeking or in auto-off it stays awake 30 s after a boot, after turning on and after USB power appears, so a computer can connect, and then for as long as a computer is talking to it (USB frames, checked by the firmware), but a computer doesn't turn it on. USB power alone (a charger) then lets it light-sleep, which stops the USB port until a restart; the page's Reboot brings it back.
- **Not measured yet:** the actual currents. BLE sleep uses the main crystal as its low-power clock (Espressif's RC-clock option supports legacy adverts and scanning only, not connections). A 32 kHz crystal on IO0/IO1 would allow lower sleep current.
- **Volume:** the slider is in dB (-40 dB to full), so each step sounds about the same.

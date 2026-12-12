# Light sleep while on, 2026-12-12 (overnight)

Firmware 11e3247fa5, ESP-IDF 5.5.1 (staying on 5.5.1 for this branch: 5.5.6 fixed nothing we could name, and
changing versions isn't needed for trackers on a map). Test scripts and logs in the session scratchpad
(`night.py`, `night2.py`, `rates.py`, `logs/night.log`).

## Set-up

- 059A and 1052 on USB, near the PC; 5DFE and 3D42 on battery, ~20 m away. Volume 0, LEDs 0.
- Light sleep while on: serial `u0` (USB power no longer holds the lock; `AWAKE_WHILE_ON` doesn't apply then).
  059A from 05:04, 1052 from 08:33. The other two stayed held awake (`AWAKE_WHILE_ON`, on battery).
- Scan flags set on every button per phase (1052 by serial, the rest over BLE). 3D42 missed f3 and f4 (the
  PC couldn't connect at that range) and stayed at f0 for those.
- The page (a phone, 59B3) stayed connected to 059A throughout: a 1M link at 30 ms.
- Light-sleep evidence: the stats characteristic (8), wakes and awake time per set, read over BLE.

## Results

- No restart, panic, hang or LP watchdog reset on any button from 04:34 to 10:08. No link to 059A dropped
  (1052's view), pool never under 81 of 84 free.
- **Tracker scanning prevents light sleep by itself.** Its scan window is the whole interval (`TRACK_PARAMS`,
  100/100 ms), so the controller never idles. Wakes per 10 min (both near buttons, `u0`):

  | flags | 059A | 1052 |
  |---|---|---|
  | f4 (FTM only) | 56 /s | 50 /s |
  | f0 (nothing) | 58 /s | 54 /s |
  | f1 (scan only) | 0 | 0 |
  | f7 (all) | 18 wakes in 9 min | 37 wakes in 9 min |

  So the f3 and f7 phases of the overnight run were awake whatever the lock said; light sleep was really
  tested in f0 (50 min, including ~20 min of auto-off) and f4 (50 min) on 059A, plus 10 min of each on both.
- With scanning on, `AWAKE_WHILE_ON` costs nothing extra: the CPU can't sleep anyway. It only matters with
  scanning off, and there light sleep ran clean (FTM on or off) in the current code.
- The two earlier light-sleep hangs (12-10, 12 min on 5.5.1, ~7 s on 5.5.6) both came after the Wi-Fi gate
  (9b987e4b23 15:04, 49f8577931 19:30), so the gate isn't what's different. Neither came back here, but these
  tests never had light sleep allowed while the Wi-Fi driver was being set up (both buttons had been up for
  hours, Wi-Fi set up while held awake, before `u0`). The 5.5.6 hang came at about 30 s uptime, `u0` at 22 s:
  the moment the gate sets Wi-Fi up. Root cause still not found.
- Not covered: light sleep on battery (only `u0` on USB power), more than two sleeping buttons, longer than
  ~50 min per setting.

## Catch-up

- 3D42 had been switched off for hours. Switched on over BLE (OP_POWER_ON) at 04:54:15 (17th try: the PC's
  dongle at 20 m). Within 30 s it was linked to 1052 and 059A, events exchanged; no link drops, no restart,
  pool min 81/84. FTM ranged it at 23–26 m from the near pair.

## Restarts and the game (from the logs)

- 059A's panic (12-11 10:31, reset reason 4): game restored (it was idle). 059A's USB reset (12-11 11:43,
  reason 11): restored, running, 21 s away counted. Every software restart in the logs was the page's reboot,
  serial `r` or a flash, all fresh by design. The starvation restart (keeps the game) has never fired.

## Pages connected, every button "not heard from" (10:30)

- The page connected to 059A, events and the battery graph arrived, but every row (059A's own too) stayed "not
  heard from" and a capture showed no clock. The page counts a button as reachable only once it has that button's
  hello (its node ID), and builds the rest from neighbour lists. The button's hello was sent once; refused by the
  frame caps (4 per link, 12 in all, de64e2e652 / cab33e9653, 12-10 22:34) it was never sent again. Main could only
  refuse a frame with the pool empty, so this came with the caps. PC test (`hellotest.py`): 1 of 8 connects to
  059A got no hello.
- a61a9a9f71: hello, heartbeat, event summary and mute frames of 64 B or less may use up to 8 per link and 18 in
  all (they sit in the small msys blocks: the large ones stay half free for receiving); the hello is retried every
  pass until it goes, and a refused unmute likewise. Flashed to 059A and 1052 (11:33, after a replug: `u0` had
  stopped their USB, and a software restart didn't bring the port back for Windows). 18 of 18 connects got the
  hello; heartbeats to a page 9 per 8 s (3 to 6 before).
- Likely also behind rows greying out or vanishing: heartbeats behind the stream's 4 per link, a neighbour unheard
  for 3 s drops out of the neighbour list (and a status event goes out); not checked in the logs.
- Not this: the page sitting on "reconnecting". The field test's firmware (0370151c97, 12-10 15:29) predates the
  caps, so it had no hello bug, but it had none of the buffer fixes either (the deadlock, the silent-link backlog
  taking every controller buffer, the starvation restart: all found later that evening).

## All four restarted at once (11:42, one trial; `startup.py`)

- 059A and 1052 on a61a9a9f71 (serial `r`), 3D42 (fac92ec971, 5.5.6) and 5DFE (64b1f0b226) restarted over BLE in
  the same second. Mesh: every link up 11 to 16 s after the restart; no link between buttons dropped in the 4 min,
  no restart. Pool never under 77 of 84 free, controller never under 12 free (after BLE start).
- A fresh page connecting to 059A every 30 s from +10 s: in every time (5 to 10 s per attempt), hello every time
  (8 of 8, within 1 s), events within 5 s of now in 4 of 8 twenty-second windows (6 to 19 s behind in the others).
- One trial only, at a few metres, two of the four on old firmware: not the field case yet.

## Stay awake while on: a setting

- `AWAKE_WHILE_ON` is now the setting "Stay awake while on" (scan flags bit 3, `CONFIG_SLEEP_ON`, set = light sleep
  allowed; clear, the default and what older pages write, = stays awake). A crash (panic, a watchdog, the LP
  watchdog) with light sleep allowed while on puts it back to stay awake, saved (diag event 16). Serial `u0` now only
  stops USB power holding it awake; to test light sleep on USB, turn the setting off as well.
- Still a workaround: main never needed it, and what in this branch makes it needed isn't known. Last night's run
  didn't find it (the scanning phases hardly slept) and a run without a failure proves nothing. Next overnight:
  the conditions of the two hangs, and the variety of conditions asked for, with the setting off.

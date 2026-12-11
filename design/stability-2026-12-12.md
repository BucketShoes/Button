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

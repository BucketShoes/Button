# Stability investigation, 2026-12-10 (evening, before the 2026-12-11 game)

Field test that afternoon: "super unstable", hard to connect from the page, hard to flash. Work below is on
3 buttons on USB (059A COM35, 1052 COM37, 5DFE COM39) plus 3D42 (the 4th, COM36 once it had a cable).

## Found

1. **USB ports dying** (the flashing trouble). IDF's USB-host lock (`CONFIG_USJ_NO_AUTO_LS_ON_CONNECTION`) decides
   the host has gone when a tick finds no USB SOF since the last; a tick interrupt held off 4 ms+ runs its catch-up
   ticks back to back, finds none, and drops its no-light-sleep lock and the BBPLL consumer. The next CPU drop to
   40 MHz stops the BBPLL and the USB block for good. Fixed (cafe2a5d9b, 9470e3810a): USB power holds our own
   no-light-sleep lock and a BBPLL consumer while on, peeking or auto-off; IDF's option is off. Since then, no
   USB loss on any button on USB power.
2. **No crash without light sleep**: 7 min mesh only + 15 min all features (scan, report, FTM/Wi-Fi), 3 buttons,
   USB awake: nothing. Network formation over 8 simultaneous restarts: full mesh in 12 to 52 s (typically 16 to 20).
3. **Slow joins**: a central's GATT discovery/subscribe to a peripheral sometimes gets no answer for 30 s (error 13,
   ATT timeout), then the link is dropped and the retry works. NimBLE msys never ran short (84/84 free, ~100 advert
   reports/s with scanning on). Cause not found yet. Likely the same thing as the page sitting on "reconnecting".
4. **Hang in light sleep** (serial `u0`: light sleep on USB power, as on a battery). 1052, IDF 5.5.1, froze about
   12 min in (20:53:04): no adverts, no USB, deaf to taps (face buttons are light-sleep wake sources), no panic,
   no watchdog. LP RAM diag: the main loop's last pass at 726.8 s, all normal, no events after. On replug it boot
   looped: **the app partition was damaged**, 0x9aadf to 0xa0000 overwritten with unknown code-like bytes and
   0xa0000 to 0x14f000 (the image's end) erased. No flash attempt logged after 20:40; every firmware flash write
   goes through the partition API (bounded) and writes to the running app abort. The coredump present was from
   0370151c97 (the field firmware), not this. Saved: scratchpad `flash_1052_erased.bin`, `lp_1052_hang.bin`.
   The user's view: the risk is per radio wake-up (adverts, connection events, scans, FTM), not per minute asleep.
5. 3D42: the PC's writes to its USB timed out (serial commands and esptool) while its output was fine; it ended
   in the ROM bootloader and needed its cell pulled. Not understood (cable or Windows driver state).

## IDF upgrade

ESP-IDF 5.5.2 to 5.5.6 release notes, C6 items that match: "could permanently hang on wake-up" (Wi-Fi power save,
light sleep), modem abnormal after light sleep with ADC initialised, BLE scan/connection coexistence assertion,
BLE waking too soon to enter sleep, multi-connection memory leaks; 5.5.3: crash from flash access in the sleep wake
process, C6 STA RX in modem state, MIC-error disconnects.

- `test/idf552` (pioarduino 55.03.37, builds with the installed PlatformIO 6.1.18): worktree
  `C:\stuff\software\repos\Button-idf552-test`, its own core dir `pio-core-idf552` (short path: Windows' command
  line limit broke the build under the scratchpad).
- `test/idf556` (pioarduino 55.03.313, needs PlatformIO 6.2.0): worktree `C:\stuff\software\repos\Button-idf556-test`,
  core dir `pio-core-idf556`, PlatformIO 6.2.0 in `C:\stuff\software\repos\pio-venv-62` (the user's own PlatformIO is
  untouched). On 5.5.6 the advert TX-power call is refused (fixed per set in 4bfeea622b); heap about the same.
- Installing a newer platform into the user's PlatformIO broke it (removed click, urllib3, cryptography, esp-pylib;
  replaced tool-esptoolpy): repaired the same evening. Never install another platform into `~/.platformio`.
  `idf_tools.py` refuses to run under Git Bash (MSYS): run PlatformIO builds from PowerShell.

## Added

- Serial commands (USB console): `f<0-7>` scan flags, `u0` light sleep on USB power (USB stops until a restart),
  `r` restart. Status line: NimBLE msys free (now, fewest) and advert reports per second. NimBLE logs at warning.
- LP watchdog (6ad9bfbfa1): armed while on, peeking or auto-off, fed every loop pass, 15 s; resets a frozen button,
  light sleep included, keeping RTC RAM. Off before deep sleep and while switched off.

## State at 21:30

- 1052 and 3D42: 99e4c9a0b3 (IDF 5.5.6 + LP watchdog). 059A: 9470e3810a (needs a replug to reflash).
  5DFE: 9470e3810a on battery, no restart in 35 min.
- Tools (scratchpad): `sup.py` (log + flash on appear, by USB serial), `poll.py` (BLE state every N s), `state.py`,
  `cfgread.py`/`cfgset.py`, `cmd.py` (BLE command, 0f = reboot), `trials.py` (formation trials), `conntest.py`.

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

## Later, 21:40 to 22:10

- **NimBLE buffer pool starved** (1052, ESP-IDF 5.5.6): at 21:40, when 059A rebooted (reflash), 1052's msys pool
  went to 0 of 84 within 30 s and never came back: no scan reports, no frames on its two remaining links (still
  "connected"), new links unanswered, heap down 15 KB. Not seen in any 5.5.1 run so far, including 8 simultaneous
  restarts. 8fdfb5fb6b: frames aren't queued below 16 free; the status line shows `acl=`, the host's count of free
  controller ACL buffers (falling with each neighbour lost = lost credits; staying up with the pool empty = a
  leak); a pool empty 30 s with the radio on restarts the button (diag event 15).
- **Light-sleep hang again**, 1052 on 5.5.6: about 7 s after `u0` (light sleep allowed, BLE running: adverts, mesh
  links, scanning). The LP watchdog reset it (reset reason wdt, nothing logged in between). So the IDF upgrade
  doesn't fix it. aaed568e5e: `AWAKE_WHILE_ON` keeps the stay-awake lock (no light sleep, BBPLL held) while on,
  peeking or auto-off on a battery too. Battery cost not measured. Off still light-sleeps.
- On 5.5.6 the per-set advert TX power call fails too (`adv tx power: ESP_FAIL`); the default (+9 dBm) applies,
  so only slow mode's +6 is lost.
- 22:04: 1052 and 3D42 on f543d000e3 (5.5.6), 059A to get aaed568e5e (5.5.1), 5DFE on 9470e3810a (no data cable).
  Mesh formed in about 20 s.

## 22:30 to 23:30: the deadlock, and overnight

- **Found: a mutual TX deadlock.** Under the stress test (`s1`: fast adverts, 30-50 ms button links), 059A and 1052
  each had all 24 controller ACL buffers full of frames for the other (`acl=0`). A frame in the controller holds
  its msys buffer, and frames over 128 B use the 24 large (320 B) ones, which the controller also needs to take
  in a link's large packets: neither could receive, so neither could ever finish sending. Links stayed up and
  nothing moved, for good. Any burst sets it off: a catch-up, a link going silent, a phone or PC connecting.
  Fixed (de64e2e652, cab33e9653): at most 4 frames in flight per link and 12 in all (half the large buffers
  stay for receiving); 30 s with no controller room or an empty pool restarts the button. With that, 5 min of
  stress plus random restarts: pool never under 75 free, controller never under 12 free.
- A starvation restart now keeps the game, as a watchdog reset does (a8789c29d5); the page's reboot and `r` still
  start fresh. A restore from flash (no RTC copy) still pauses the clocks except in teams mode.
- Still open: under stress, links fail to set up (0x23e), time out (0x208) and connects go unanswered ~10 s.
  Overnight test to tell contention from a fault: phases with scanning/FTM on and off.
- Serial `c`: the whole event log to every button link again (a far-behind button's catch-up, as load).
- Overnight (scratchpad `overnight.py`, results in `logs/overnight.log`): 15 min phases, repeating: normal f7;
  normal f0; catch-up load each minute f0; the same f7; stress f7; stress + catch-up. No restarts.
  23:45 restart: 1052, 3D42 (b7f8cdbcbd, 5.5.6) and 5DFE (64b1f0b226, 5.5.1) take serial commands; catch-up
  phases send `c` (push) or `b` (pull: an empty summary, so every neighbour sends its whole catch-up) to one at
  random each minute. 059A (cab33e9653, no data cable) only gets scan flags over BLE.

## Overnight results (2026-12-11)

- Valid until the buttons' 2 h idle auto-off (5DFE 01:43, 1052/3D42 02:19); after that they were switched off
  (button links dropped, light sleep, USB console stopped), so the later phases tested nothing. Next time: keep
  them active (a tap, or a test command that counts as activity).
- 23:45 to 02:19, two rounds of A to F on 1052, 3D42 (5.5.6) and 5DFE (5.5.1): no failed link set-ups (0x23e),
  one supervision timeout (all three, phase C, the same link event), no unanswered connects, no starvation, no
  restart, no panic. Pool never under 83 free; controller never under 12 free; the 12-frame cap was reached in
  catch-up and stress phases. Scanning/FTM on or off made no difference to link failures: the failures seen
  earlier came with restarts (the churn script) and PC connections, not with scanning.
- Switched off from ~02:19 to 10:40, 1052 and 3D42 light-slept with BLE (slow adverts, phone-connectable) for
  8 h without hanging (uptime 39 400 s at 10:39).
- **059A panicked at 10:31:47** (5.5.1, 64b1f0b226, on since 00:20): load access fault in the BLE controller's
  task: `r_ble_ll_hci_cmd_proc` → `r_ble_ll_conn_hci_rd_rem_ver_cmd` → `r_ble_ll_ctrl_proc_start` →
  `r_ble_ll_conn_enqueue_pkt` → `r_ble_lll_conn_txbuf_insert_after` (null). NimBLE's host sends Read Remote
  Version on every new connection; this came as the PC connected to change its settings (10:31:4x). A bug in
  ESP-IDF 5.5.1's closed BLE controller. The panic restart keeps the game (RTC copy).

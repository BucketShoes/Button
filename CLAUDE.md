# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

ESP32-C6 firmware in C on ESP-IDF 5.5.1 (PlatformIO, not Arduino), a Web Bluetooth control page in `docs/`, a KiCad
board and a case. The code comments and `design/` carry the reasons things are as they are: read the doc and the
comment block above the code before changing an area.

## The docs

- `README.md`: the GitHub front page, with building, flashing and the repo map.
- `design/plans.md`: what's done, planned and wished for, with the user's own loose notes at the end. Often behind the code.
- `design/lines-timeline.md`: lines (tug-of-war, forge-a-path), forming them by holding, the event log in flash, rewind.
- `design/event-sync.md`: how all state moves between nodes as events; holds, line forming, admin actions, holes.
- `design/ble-protocol.md`: characteristics, commands, frame and event layouts, for writing a controller.
- `design/ble-network.md`: the BLE mesh's radio plan, scaling and ideas (its streams were replaced by events).
- `design/power-lifecycle.md`: on, auto-off, peek, off, shipping, low, dead, overdischarge; USB; where awake time goes.
- `design/map.md`: Wi-Fi FTM ranging between nodes, the radio schedule, calibrating, laying nodes out on the map.
- `design/trackers.md`: scanning for BLE devices (iTags, phones), reports and how they spread; enrolment (not built).
- `design/locating.md`: placing those devices on the map: the signal model, the filter, listening time.
- `design/update.md`: updating the firmware over Bluetooth: the loader (`loader/`), its page (`docs/update.html`), the
  partitions.
- `design/logging.md`: the scan log on each node, downloading it, and the page's recording.
- `design/audio.md`: the FM synth, the sound sets, the amp and PDM.
- `design/mechanics.md`: game mechanics nodes could run (ideas).
- `design/hardware.md`: board b43's pins, nets, LEDs, displays and power; the XIAO and devkit builds.
- `design/next-revision.md`: feedback on the first boards and cases, and what to change.
- `design/wifi.md`: reaching the network without a BLE browser (parked options).
- `design/design-notes.md`: the original concept notes (legacy, not updated).
- `design/notes/`: dated investigations: start-up faults and brown-outs, light-sleep stability, the event gap.
- `tools/bench/README.md`: scripts for dumps, flashing and reading nodes over BLE.
- `LICENSE-hardware.md`: licence for the hardware and docs (the firmware's is `LICENSE`).

## Mistakes to avoid

- **Docs and comments are sometimes out of date, and status lines often are** ("not tested yet", "not built",
  November 2026 status sections). The code wins: check it, the logs and dumps, and say what they show or that you
  don't know. Fix an out-of-date doc when you find one; don't write new "not tested yet" notes.
- **Some settings and code are workarounds** for hardware or IDF problems, not features; the comment or doc next to
  them says so. Don't build on them, and say so when describing them.
- **Don't assume why a button reset; check its logs.** The 2026-12-01 start-up fault notes describe hardware states
  that no longer apply (a unit with no cell, or an extra capacitor on 3V3_SW), so they don't explain resets now.
- **Power behaviour:** say which choice (on, off, shipping), which battery level, and "in the current code"; the design
  is expected to change. Overdischarge is the last protection (there is no protection IC) and must not be loosened;
  low and dead behave differently from normal too. At those lower levels and in the lower power modes, USB VBUS being
  present doesn't mean there's enough power to charge the cell and run (in the higher ones that's fine to assume), so
  they sleep by their own rules even with a working USB connection. Before adding anything periodic, read the rules in
  `design/power-lifecycle.md` (the paragraph before "USB betrayal").
- **Dump before flashing or pressing Defaults:** both clear the diagnostics (`tools/bench/dumpall.py`).

## The control page

The user sees the system through the page and thinks of features by where they sit on it, so use its names for
things. It may be restructured, so refer to controls by name and function, not position. Run it with `?demo` (five
simulated buttons, about a day of fake history): it is the only way to exercise page changes without a button.
The ⓘ help texts and tooltips say what each control does.

What it can do that's easy to miss (search for the word when it's relevant):
- **Rewind** (tap a moment on the Timeline): every node's owner, clocks, wins and lines back to as they were then.
- **Timeline:** a whole game from any one node; round marks and per-team totals; the event list in words; export and
  import of the events.
- **Copy to all** (a node's settings): the usual way settings are changed, set one node up and copy it to the rest.
- **Calibrate** (Map): nodes in a pile, works out each board's FTM offset. Also there: turn, flip, lock, mobile, GPS,
  satellite, what the lines between nodes show, the radio schedule, devices heard, trackers.
- **Lines:** order, owners, retake and advance times, what happens when two neighbours are held at once.
- **Game pause and resume** for every node, sounds and identify in sync, battery graph, scan log download, installs as
  an app and works offline.

Controls whose effect isn't obvious from the label:
- **Defaults** (also BOOT held 8 s): default settings, out of any line, game reset, diagnostics cleared.
- **Reboot** starts the game fresh, after first dropping off the USB bus for 3 s so a PC that gave up on the port
  enumerates it again. **Power off** drops the button out of the network (the others keep its last state).
- Most of what the page does to a button is an admin event, logged in every button's timeline; the map's Lock,
  Free, Free all and Save layout are too (place events). Round marks, Clear, the map's origin and the tracker levels
  stay in the browser.

## Repo rules

- Never commit the Windows username or absolute user paths; use relative paths or `%USERPROFILE%`.
- Git tags are kept. `design/notes/` entries are kept as found.
- `docs/` is the published website (GitHub Pages): only website files go there. The deployed branch is the user's
  setting, not necessarily `main`.

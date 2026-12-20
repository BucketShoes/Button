# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

ESP32-C6 firmware in C on ESP-IDF 5.5.1 (not Arduino), a Web Bluetooth control page in `docs/`, a KiCad board and a
case. `README.md` has the overview and build steps; [INDEX.md](INDEX.md) says what each Markdown file holds. The code
comments and `design/` carry the reasons things are as they are (many are dated fault investigations): read the doc
and the comment block above the code before changing an area.

Docs lag the code in places. `config_defaults()` is the truth for defaults (it sets volume 100 and LED level 255;
some text says 80 and 128). `design/ble-network.md` is partly superseded by `design/event-sync.md` (its streams,
commands and relay rule are gone; its radio plan, identity and network time still hold). `design/design-notes.md` is
the pre-firmware concept, kept as written. The bottom of `design/plans.md` is the user's raw bug and idea list, not
decisions.

## Features and where they live

| Feature | Code | Read | Easy to miss |
|---|---|---|---|
| Hold to capture, pause, reset, power off; modes; lines | `main.c` (`hold_progress`, `form_*`, `line_*`) | `user-guide.md` "Behaviour", `event-sync.md` "Lines" | A hold is only final when let go. Held on to power-off, the pause and reset on the way never happened. Every button works out a formed line from the same hold events. |
| Power states, battery, deep sleeps, USB | `main.c` (`power_set`, `batt_*`, `deep_sleep`, `usb_lock_update`) | `power-lifecycle.md` | Battery % is an estimate of open-circuit voltage. The levels low, dead and overdischarge each constrain what may run. |
| Event network, timeline log, rewind | `mesh.c`, `tlog.c`, `ble.c`; page: `timeline.js` | `event-sync.md`, `lines-timeline.md` "Timeline", `ble-protocol.md` "Network" and "Events" | Page actions are events too. Rewind is op 21 plus snapshots with cause 6; the timeline keeps what really happened. |
| Devices heard (trackers, phones) | `scan.c`; page: `locate.js` (a grid filter, run in a worker), `map.js` | `trackers.md`, `locating.md` | Reports are not events: a RAM ring, passed on live, never logged. Tracker enrolment is specced but not built. |
| Map: FTM ranging, node places | `ftm.c`; page: `map.js` | `map.md` | Wi-Fi runs only in short windows on network time. A node's place is cm from an origin that only phones keep. |
| Scan log and page recording | `slog.c`; page: `slog.js` | `logging.md` | The scan log is a debug log, apart from the timeline. Download works only over a direct link. |
| Sound | `synth.c`, `sounds.c`, `audio.c`, `adpcm.c`; admin sounds in `main.c` | `audio.md` | A sound can start at a network time, to the sample. The music clip needs the audio partition flashed. |
| Diagnostics | `diag.c`, `stats.c`, wake log in `main.c`, `usb_debug` (op 26) | `power-lifecycle.md` "Radio-start faults", `ble-protocol.md` | Records live in RTC RAM and an NVS fault list, and are read with `tools/diag_read.py`. |
| Wi-Fi in firmware | `ftm.c` only | `wifi.md` (remote access, parked, nothing built) | |
| Board and case | `pcb/`, `case/` | `hardware.md`, `next-revision.md` | The KiCad files, not the scripts that first generated them, are the source. |

**Control page.** Run it with `?demo` for five simulated buttons (Bridge, Gate, Shrine, Tower, Catapult) with about a
day of fake history and fake devices; the demo is the only way to exercise page changes without a button. Sections:
the overview and game bar, Global actions, Lines, Map, Logs, Devices heard, Timeline (with its Battery graph, event
list and Rewind), then a panel per button whose Advanced section holds its settings, wake log, radio stats, scan log,
power and reboot. The ⓘ help texts in the page are worth reading. `.claude/launch.json` hardcodes port 8765 in the
server command, but the preview tool may remap the port it opens; open `http://127.0.0.1:8765/?demo` directly.
There is no pairing or PIN: a command sent to one button reaches them all.

## Commands not in the README

- Run `pio` from PowerShell (IDF's installer refuses Git Bash). Never upload, erase or open any serial port with a
  port you picked yourself, even as a dry run: a button may be on it. To see what an upload would run, use
  `UPLOAD_ALL_DRY=1` or print `env.subst("$UPLOADCMD")` from an extra script on a build-only run.
- Flashing extra partitions must ride on the normal Upload task, not a custom target: VS Code passes the chosen
  `--upload-port` only to its built-in tasks. `tools/audio_flash.py` does this for the audio partition.
- Every upload goes through `tools/flash_logged.py`, which appends to `%USERPROFILE%\button\flash-log.csv`.
- To try another IDF or platform version, use a separate git worktree with its own `PLATFORMIO_CORE_DIR` on a short
  path. Adding a platform to `~/.platformio` once broke the user's `pio`.
- Firmware C built on a PC (run the .exe from PowerShell): `gcc -O2 -std=c11 -Wall -ffp-contract=off -Isrc src/synth.c src/sounds.c tools/render_sounds.c -lm -o build/render_sounds.exe`
  (no FMA contraction, because the C6 has none), and `tools/adpcm_check.c` (its header has the command).
- `tools/bench/` (see its README) talks to buttons over USB or BLE; BLE works when a USB port is dead. `dumpall.py`
  resets each button twice and cuts the flash dump by a hardcoded partition layout, so update it if `partitions.csv`
  changes. Look there before writing a new script. Other tools: `led_video.py` (awake time from slow-motion video of
  the debug awake LED), `make_test_audio.py` with `transcode.ps1` (music clip), `fetch_3d_models.py` (KiCad 3D models).
- Serial console lines (`serial_cmd_poll` in `main.c`): `f0`-`f7` scan flags, `n` network time, `j` jump network
  time, `u0` light sleep on USB power (the USB port stops until restart), `a1` trace, `s1` BLE stress, `b`/`c`
  catch-up, `r` restart.

There is no test suite: changes are checked on buttons, in the demo, or with the PC builds.

## Traps

- Attaching JTAG/GDB resets the button (so does calling a target function from GDB). Ask before attaching to a unit
  whose state matters. Don't break a USB port on purpose to test recovery.
- The cell has no protection IC; the firmware is the overdischarge protection. Overdischarge never turns PWR_EN on
  and never reads the cell; with USB present it wakes on a timer only, because a weak supply can read VBUS high
  without charging. Don't relax its entry or recovery to fix a symptom. Before adding any periodic write, wake or
  reading, check it against low, dead and overdischarge.
- PWR_EN switches VSYS and 3V3_SW. Write it only through `pwr_en_write()`, which soft-starts the rise because
  3V3_SW's capacitance shares charge with the MCU rail and can dip under the brown-out level. It also closes the
  charger's only full path into the cell, so it is held on while USB reads high (`charge_hold`). Brown-outs at the
  auto-off display flash are an open investigation (`design/plans.md`).
- A radio start can hang in libphy after a brown-out. `diag.c` aborts it after 6 s, and `s_rec_*` in `main.c`
  escalates over repeated faults (see the comment block there). `design/notes/startup-fault-investigation-notes.md`
  has the evidence and the untested ideas.
- Light sleep with BLE running has hung buttons. USB power holds its own no-light-sleep lock (`usb_lock_update`)
  because IDF's `CONFIG_USJ_NO_AUTO_LS_ON_CONNECTION` let the USB port die; leave that option off.
- Two watchdogs: the task watchdog panics at 10 s, and the LP watchdog resets after 15 s without a game-loop pass
  (armed while on, peeking or auto-off). Don't block the loop.
- NimBLE buffer limits are tuned from a real deadlock: two buttons each filled the controller's 24 large buffers
  with frames for the other and neither could receive again. `ble.c` caps frames in flight (4 per link and 12 in all
  for the stream, a few more for small control frames); don't raise the caps. A button must send its hello before
  anything else on a link. `ble.c` includes a private NimBLE header, so it is tied to the IDF version.
- IDF versions: 5.5.1 is the field firmware (it has a closed-controller panic in `r_ble_ll_conn_hci_rd_rem_ver_cmd`
  that was seen once). 5.5.6 was tried and showed a pool-starvation lockup and a refused per-set advert TX power
  call. Don't upgrade casually; see `design/notes/stability-2026-12-10.md` and `stability-2026-12-12.md`.
- `ftm.c`'s timing constants (deadlines, waits after a failed session) come from crashes in IDF's FTM; read
  `design/map.md` "Ranging" before changing them. The Wi-Fi driver isn't initialised before the mesh has 3 links
  (`wifi_gate` in `mesh.c`) because initialised-but-stopped Wi-Fi broke light sleep.
- Only IO0-IO7 can wake from deep sleep. `VBAT_SENSE` reads VSYS, not the cell. The displays and LED chain lose their
  state when their rails drop. Holding BOOT through a brown-out restarts into the ROM loader, so LED brightness is
  capped while BOOT is down.
- Open: event lists can have holes after a catch-up burst (`design/notes/event-gap-2026-12-14.md`).

## Things that must change together

A stored or logged field never changes meaning. "Change the default" means `config_defaults()` only, since saved
settings, timeline SETTINGS events and page copies record what a button had.

- `config_t` (`config.h`) is also the BLE config characteristic. Bump `CONFIG_VERSION` on any change and add the
  migration in `config.c`. Mirror it in `docs/index.html` (`CONFIG_VERSION`, `CONFIG_LEN`, `configOk`) and
  `design/ble-protocol.md`.
- Event types: the `EV_*` enum in `main.c` and `EV` in `docs/index.html` (with `timeline.js`); command opcodes: the
  `OP_*` enum in `main.c` and `OP` in the page. `PROTO_VERSION` (`main.c`) and `FRAME_VERSION` (`mesh.c`) change
  with the page. An event is at most `TLOG_PL_MAX` (100) bytes. The sound ids are listed in both `main.c` and the page.
- `docs/demo.js` re-implements the game rules and event logging for the demo; keep it in step with visible changes.
- `synth.c`, `sounds.c` and `adpcm.c` must stay free of ESP-IDF headers (the PC tools compile them);
  `tools/make_test_audio.py`'s encoder must stay bit-exact with `adpcm.c`. Note sequences are read in place while
  playing, so they must be static.
- `partitions.csv` offsets are hardcoded in `tools/audio_flash.py` and used by `tools/bench/dumpall.py`.
- `diag.c`'s record layout and `tools/diag_read.py`.
- `docs/sw.js` lists the files to cache for offline use: add new page files there and bump `CACHE`.

The app version is the commit hash from `git describe --always --dirty --abbrev=10 --exclude=*` (never a tag), set in
`CMakeLists.txt` and refreshed by `tools/build_version.py`.

## Repo rules

- Never commit the Windows username or absolute user paths; use relative paths or `%USERPROFILE%`. Local one-off
  files live in `%USERPROFILE%\button\`.
- Git tags are kept. `design/notes/` entries are kept as found.
- Only website files go in `docs/` (GitHub Pages). The deployed branch is the user's setting, not necessarily `main`.

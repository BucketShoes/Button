# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

ESP32-C6 firmware in C on ESP-IDF 5.5.1 (not Arduino), a Web Bluetooth control page in `docs/`, a KiCad board and a
case. `README.md` has the overview and build steps; [INDEX.md](INDEX.md) says what each Markdown file holds. The code
comments and `design/` carry the reasons things are as they are: read the doc and the comment block above the code
before changing an area. The user mostly sees the system through the control page, so the vocabulary below is the one
to talk in.

## Reading the docs: what to distrust

- **"Not tested yet" in a doc or commit is not evidence.** Such notes were written when the code was, and the thing was
  usually tested within minutes or in the daily field runs. Check the logs, dumps and field runs, then say what they
  show, or that you don't know. Don't write new "not tested yet" notes, and don't add deliberate-crash checks (the
  real daily crashes are the test).
- Known stale: the "Where the code is now (2026-11-21)" and "Stages" status in `ble-network.md` (it describes legacy
  1M adverts, 4 connections, stages "not yet tested on buttons"); "built, not yet tested" for lines in
  `lines-timeline.md`; "5 boards arrived, not yet powered" in `hardware.md`; `plans.md` "Next stages" items 1
  (timeline) and 5 (map), which are built; `design-notes.md` (the pre-firmware concept). `trackers.md` "Freshness" is
  replaced by `locating.md` "Hits and misses". `config_defaults()` beats any doc for defaults (volume 100, LED level
  255; some text says 80 and 128). The bottom of `plans.md` is the user's raw bug and idea list, not decisions.
- **Long investigations ending in a workaround or mitigation** (`design/notes/`, "Radio-start faults" in
  `power-lifecycle.md`): read them for what was learnt, not as the current state. The 2026-12-01 start-up fault was
  inrush resets seen on hardware states (a unit with no cell, or an extra capacitor on 3V3_SW) that no longer apply.
  Brown-out resets seen since (059A and 1052 in auto-off, 2026-12-19/20) are **unexplained until the logs show a cause**;
  the user expects brown-outs only when the cell is below about 2.56 V. Say what the evidence is.
- When describing power behaviour, say which choice (on, off, shipping), which battery level, and "in the current
  code". The design is expected to change (for example low and dead may become durable states).

## The control page: what you see and what it touches

Run it with `?demo`: five simulated buttons (Bridge, Gate, Shrine, Tower, Catapult, the last mobile, in one-timer mode,
low battery) with about a day of fake history and a few dozen fake devices. The demo is the only way to exercise page changes
without a button. `.claude/launch.json` hardcodes port 8765 in the server command but the preview tool may remap the
port it opens, so open `http://127.0.0.1:8765/?demo` directly. The ⓘ help texts and tooltips in the page are worth
reading. "Admin" below means an event from the page's origin, logged in every button's timeline (shown as a diamond).

| You see | What it is and what it touches |
|---|---|
| Game bar: Pause game, Resume game | Admin to every button. Stops every clock; a lid press during it captures nothing. Resume puts each button back as it was (paused or uncaptured ones stay so). |
| Overview row per button | Name, battery, and a box per team: thick border in the team colour, filled = owner, underlined time = that clock is running, blinking = won, a small pie = someone is holding the lid for that team. The word before the % is the power state (for example auto-off). Tap a row for its panel. Rows named `Button-XXXX` with `waiting…` are known by id only so far. |
| "Connected directly": Active / Passive chips | The links this page holds, with PHY, interval, RSSI. Only the active link carries the network's events; tap a passive one to switch. Firmware, Wake log, Radio stats, scan log download and USB operations need a direct link; "indirect" buttons are reached through the network. |
| Panel: banner, clocks, Start / Pause / Reset / Identify, Owner, sound list | Each is one admin op (clocks −1m/−10s/+1m/+10s/Set, owner, sounds by id). "Owns it" is the team colour; a lid press is a "hold". Identify flashes displays and ring with beeps for 3 s. |
| Advanced: settings | The `config_t` fields, saved on the button (logged as ⚙). Durations apply at once only if nothing has happened since the last reset. **Copy to all** sends everything but the name (and not the FTM offset). **Defaults** (red) restores default settings, takes it out of any line, resets the game and **clears the diagnostics** (fault list, RTC record, wake log), the same as BOOT held 8 s; it keeps the FTM offset. A new firmware image also clears the diagnostics, so dump with `dumpall.py` before flashing. |
| Settings that change power behaviour | Idle times (half the LEDs 11 min, dim 31, auto-off 61, off 121; 0 never). Scan for devices (the radio receives nearly all the time, so it can hardly light-sleep), Send them to the network, Range for the map (Wi-Fi FTM), Wi-Fi power, **Stay awake while on** (workaround for a light-sleep hang; light sleep is allowed by default since 2026-12-18), **Power rails held on** (PWR_EN held while on or auto-off; default on since 2026-12-20, a mitigation for brown-outs at the auto-off display flash). |
| Power: On, Off, Shipping, Reboot | Off drops the button out of the network (the others keep its last state, "off"). Shipping is deep sleep with BLE off. Reboot starts the game fresh, after first dropping off the USB bus for 3 s so a PC that gave up on the port finds it again. Disconnect / Reconnect are page-local. |
| Global actions | Play/Stop a sound on every button (starts together, a second ahead on network time), Identify all (flashes at network time + 1 s: how together they flash shows how well the clocks agree), Power on all / off all, Disconnect all (page only). |
| Lines | Tug-of-war or forge-a-path, retake and advance seconds, the team beyond each end, and an ordered list of buttons. Save sends the whole line to every button. While in a line a button runs teams-only. |
| Map | Page-local: Save layout, Free all, Turn, Flip, Range offset, the origin arrows, tracker levels (kept in this browser). Sent to buttons: Lock/Mobile (a place event), Calibrate (each node's FTM offset). Red range lines mean the layout is over 3 m off that range. |
| Logs | Recording (every frame this page receives, in IndexedDB) and the scan-log-to-CSV converter. The scan log itself is downloaded from a button's Advanced (direct link only); Erase starts a new epoch. |
| Devices heard | Per device, each button that hears it with its loudest RSSI (closer to 0 is nearer), × for more than one advert in a period, "missed" for adverts a button should have heard. Phones' addresses rotate about every 15 minutes, so one phone shows up as many devices. |
| Timeline, Battery, Event list | Bars in the owner's colour (hatched stopped, cross-hatched game-paused), marks for captures, admin changes, wins, rewinds, resets, settings, line changes, restarts, and lid presses under each row. "Round starts/ends here" is page-only (time owned per team). **Rewind to here** pauses the game and sends each button its state at that moment (op 21; a win since is undone); it stays paused until Resume game. **Clear** removes only this page's copy. The battery graph is built from status events (one per 2 % move, at most once a minute), so it lags; its lanes show idle states and USB. |

## Tools and the bench

- **Never open, flash or erase a port you chose yourself.** Find a button's port by USB serial number (the chip's base
  MAC; its BLE name `Button-XXXX` is the BT MAC's last 4 hex, base + 2). The user flashes from VS Code with a hand-picked
  port; `pio run -t upload --upload-port <port>` only to a port they named.
- **Watchers may be running.** On 2026-12-20 four `sup.py` watchers (059A, 1052, 3D42, 5DFE) were running, from
  `%USERPROFILE%\button\bench` (outside the repo; its README lists everything there). Each holds its button's port, logs the
  USB console with host time to `logs\<name>.log`, re-sends its `--init` command (`a1`, the advert/scan trace) every
  minute and after each restart, sends the text of a `cmd_<name>` file as a serial command, and with `--flash` writes the
  `--proj` worktree's build once at its start. Check with `Get-CimInstance Win32_Process` before touching a USB port or
  starting another watcher.
- **Getting USB going, or testing without it, over BLE** (works when the PC marked the port failed): `tools/bench/usbdbg.py <name>
  [sub args]` is op 26 (`design/ble-protocol.md`): sub 6 takes it off the bus for N ms (what Reboot does first), 5 resets
  the USB block, 2/3/4/7 set pulls, pad, bus clock and pull-up strength by hand, and with no sub it prints the USB state
  (including whether the PC is sending frames). `cmd.py <name> <hex>` sends any command (reboot is `0f`); `state.py`,
  `stats.py`, `cfgread.py`/`cfgset.py` read state, radio stats and settings; `bleslog.py` downloads the scan log.
  Serial `u0` (or op 26 sub 1) stops USB power keeping it awake, to test light sleep on USB; the port then stops until restart.
- **Evidence off a unit:** `tools/bench/dumpall.py` (all USB buttons: LP RAM first, the whole flash, then nvs, scan log,
  watchdog dump, core dump, timeline, decoded `diag.txt` and `timeline.txt`; resets each button twice; its split uses a
  hardcoded partition layout). `tools/diag_read.py` decodes the diag record. A core dump needs the ELF that wrote it,
  named by the start of its ELF hash: copy `.pio/build/button/firmware.elf` aside before rebuilding when buttons run
  it. Dumps go in `dumps/` (gitignored). Other tools: `led_video.py` (awake time from slow-motion video of the debug
  awake LED), `make_test_audio.py` with `transcode.ps1` (music clip), `fetch_3d_models.py` (KiCad 3D models).
- Serial console lines (`serial_cmd_poll` in `main.c`): `f0`-`f7` scan flags, `n` network time, `j` jump network
  time, `u0`/`u1`, `a1` trace, `s1` BLE stress, `b`/`c` catch-up pull/push, `r` restart.
- Run `pio` from PowerShell (IDF's installer refuses Git Bash). Flashing extra partitions must ride on the normal
  Upload, not a custom target: VS Code passes `--upload-port` only to built-in tasks. Every upload goes through
  `tools/flash_logged.py` (`%USERPROFILE%\button\flash-log.csv`). Try other IDF versions only in a separate worktree
  with its own `PLATFORMIO_CORE_DIR` on a short path; installing a platform into `~/.platformio` once broke `pio`.
- PC builds of firmware C (run the .exe from PowerShell): `gcc -O2 -std=c11 -Wall -ffp-contract=off -Isrc src/synth.c src/sounds.c tools/render_sounds.c -lm -o build/render_sounds.exe`
  and `tools/adpcm_check.c` (its header has the command).

There is no test suite: changes are checked on buttons, in the demo, or with the PC builds.

## Features and where they live

| Feature | Code | Read | Easy to miss |
|---|---|---|---|
| Hold to capture, pause, reset, power off; modes; lines | `main.c` (`hold_progress`, `form_*`, `line_*`) | `user-guide.md` "Behaviour", `event-sync.md` "Lines" | A hold is only final when let go. Held on to power-off, the pause and reset on the way never happened. Every button works out a formed line from the same hold events. |
| Power states, battery, deep sleeps, USB | `main.c` (`power_set`, `batt_*`, `deep_sleep`, `usb_lock_update`) | `power-lifecycle.md` | Battery % is an estimate of open-circuit voltage. Low, dead and overdischarge each constrain what may run. |
| Event network, timeline log, rewind | `mesh.c`, `tlog.c`, `ble.c`; page: `timeline.js` | `event-sync.md`, `lines-timeline.md` "Timeline", `ble-protocol.md` "Network" and "Events" | Page actions are events too. Rewind is op 21 plus snapshots with cause 6; the timeline keeps what really happened. |
| Devices heard | `scan.c`; page: `locate.js` (a grid filter in a worker), `map.js` | `trackers.md`, `locating.md` | Reports are not events: a RAM ring, passed on live, never logged. Tracker enrolment is specced, not built. |
| Map: FTM ranging | `ftm.c`; page: `map.js` | `map.md` | Wi-Fi runs only in short windows on network time. A node's place is cm from an origin only phones keep. |
| Scan log, page recording | `slog.c`; page: `slog.js` | `logging.md` | A debug log, apart from the timeline. |
| Sound | `synth.c`, `sounds.c`, `audio.c`, `adpcm.c`; admin sounds in `main.c` | `audio.md` | `AMP_WAKE_MS` (120 ms) being shorter than the amp's start-up is intended; put the important part of a sound about 250 ms in. The music clip needs the audio partition flashed. |
| Diagnostics | `diag.c`, `stats.c`, wake log in `main.c`, `usb_debug` | `power-lifecycle.md`, `ble-protocol.md` | RTC RAM record plus an NVS fault list (first 10 kept). |
| Wi-Fi remote access | none (Wi-Fi in firmware is `ftm.c` only) | `wifi.md` (parked) | |
| Board and case | `pcb/`, `case/` | `hardware.md`, `next-revision.md` | The KiCad files, not the scripts that first generated them, are the source. |

## Traps

- Attaching JTAG/GDB resets the button (so does calling a target function from GDB). Ask before attaching to a unit
  whose state matters. Don't break a USB port on purpose to test recovery.
- The cell has no protection IC; the firmware is the overdischarge protection. Don't relax its entry or recovery to fix
  a symptom (with USB present it wakes on a timer only, because a weak supply can read VBUS high without charging).
  Before adding any periodic write, wake or reading, check it per level: low is within the flash's rating; dead allows
  one write at the transition and no regular ones; overdischarge never writes a status, snapshot or log, never raises
  PWR_EN and never reads the cell.
- PWR_EN switches VSYS and 3V3_SW. Write it only through `pwr_en_write()` (it soft-starts the rise). It also closes the
  charger's only full path into the cell, so it is held on while USB reads high (`charge_hold`).
- A radio start can hang in libphy after a fault; `diag.c` aborts it after 6 s and `s_rec_*` in `main.c` escalates over
  repeated faults (see the comment block there).
- Light sleep with BLE running has hung buttons. USB power holds its own no-light-sleep lock (`usb_lock_update`)
  because IDF's `CONFIG_USJ_NO_AUTO_LS_ON_CONNECTION` let the USB port die; leave that option off.
- Two watchdogs: the task watchdog panics at 10 s, and the LP watchdog resets after 15 s without a game-loop pass
  (armed while on, peeking or auto-off). Don't block the loop.
- NimBLE buffer limits are tuned from a real deadlock (two buttons each filled the controller's 24 large buffers with
  frames for the other). `ble.c` caps frames in flight (4 per link and 12 in all for the stream, 8 and 18 for small
  control frames); don't raise them. A button must send its hello before anything else on a link. `ble.c` includes a
  private NimBLE header, so it is tied to the IDF version.
- IDF 5.5.1 is the field firmware (one closed-controller panic seen in `r_ble_ll_conn_hci_rd_rem_ver_cmd`). 5.5.6 was
  tried and showed a pool-starvation lockup and a refused per-set advert TX power call. Don't upgrade casually; see
  `design/notes/stability-2026-12-10.md` and `-12-12.md`.
- `ftm.c`'s timing constants come from crashes in IDF's FTM; read `design/map.md` "Ranging" before changing them. The
  Wi-Fi driver isn't initialised before the mesh has 3 links (`wifi_gate` in `mesh.c`).
- Only IO0-IO7 can wake from deep sleep. `VBAT_SENSE` reads VSYS, not the cell. The displays and LED chain lose their
  state when their rails drop. Holding BOOT through a brown-out restarts into the ROM loader, so LED brightness is
  capped while BOOT is down.
- Open: event lists can have holes after a catch-up burst (`design/notes/event-gap-2026-12-14.md`; the fix is planned
  with a formats review after the map merges).
- No pairing or PIN: a command sent to one button reaches them all.

## Things that must change together

A stored or logged field never changes meaning. "Change the default" means `config_defaults()` only, since saved
settings, timeline SETTINGS events and page copies record what a button had.

- `config_t` (`config.h`) is also the BLE config characteristic. Bump `CONFIG_VERSION` on any change and add the
  migration in `config.c`. Mirror it in `docs/index.html` (`CONFIG_VERSION`, `CONFIG_LEN`, `configOk`) and
  `design/ble-protocol.md`.
- Event types: the `EV_*` enum in `main.c` and `EV` in `docs/index.html` (with `timeline.js`); command opcodes: the
  `OP_*` enum in `main.c` and `OP` in the page; sound ids in both. `PROTO_VERSION` (`main.c`) and `FRAME_VERSION`
  (`mesh.c`) change with the page. An event is at most `TLOG_PL_MAX` (100) bytes.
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

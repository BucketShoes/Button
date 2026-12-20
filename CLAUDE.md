# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

ESP32-C6 firmware in C on ESP-IDF 5.5.1 (not Arduino), a Web Bluetooth control page in `docs/`, a KiCad board and a
case. `README.md` has the overview and build steps; [INDEX.md](INDEX.md) says what each Markdown file holds. The
code comments and `design/` carry the reasons things are as they are (many are dated fault investigations): read
the doc and the comment block above the code before changing an area.

Docs lag the code in places. `config_defaults()` is the truth for defaults (it sets volume 100 and LED level 255;
some text says 80 and 128). `design/ble-network.md` is partly superseded by `design/event-sync.md`: its streams,
commands and relay rule are gone, while its radio plan, identity and network time still hold. The bottom of
`design/plans.md` is the user's raw list of bugs and ideas, not decisions.

## Commands not in the README

- Run `pio` from PowerShell (IDF's installer refuses Git Bash). Never upload, erase or open any serial port with a
  port you picked yourself, even as a dry run: a button may be on it. To see what an upload would run, use
  `UPLOAD_ALL_DRY=1` or print `env.subst("$UPLOADCMD")` from an extra script on a build-only run.
- Flashing extra partitions must ride on the normal Upload task, not a custom target: VS Code passes the chosen
  `--upload-port` only to its built-in tasks. `tools/audio_flash.py` does this for the audio partition.
- Every upload goes through `tools/flash_logged.py`, which appends to `%USERPROFILE%\button\flash-log.csv`.
- To try another IDF or platform version, use a separate git worktree with its own `PLATFORMIO_CORE_DIR` on a short
  path. Adding a platform to `~/.platformio` once broke the user's `pio`. `design/notes/stability-2026-12-10.md`
  records the 5.5.2 and 5.5.6 trials.
- Page without hardware: `py -m http.server 8765 --bind 127.0.0.1 --directory docs`, then open with `?demo`.
- Firmware C built on a PC (run the .exe from PowerShell): `gcc -O2 -std=c11 -Wall -ffp-contract=off -Isrc src/synth.c src/sounds.c tools/render_sounds.c -lm -o build/render_sounds.exe`
  (no FMA contraction, because the C6 has none), and `tools/adpcm_check.c` (header has its command).
- `tools/bench/` (see its README) talks to buttons over USB or BLE; BLE works when a USB port is dead. `dumpall.py`
  resets each button twice. Look there before writing a new script.
- Serial console lines (`serial_cmd_poll` in `main.c`): `f0`-`f7` scan flags, `n` network time, `j` jump network
  time, `u0` light sleep on USB power (the USB port stops until restart), `a1` trace, `s1` BLE stress, `b`/`c`
  catch-up, `r` restart.

There is no test suite: changes are checked on buttons, in the demo, or with the PC builds.

## Hardware traps

- Attaching JTAG/GDB resets the button (so does calling a target function from GDB). Ask before attaching to a unit
  whose state matters.
- Don't break a USB port on purpose to test recovery.
- The cell has no protection IC; the firmware is the overdischarge protection. Overdischarge never turns PWR_EN on
  and never reads the cell; with USB present it wakes on a timer only, because a weak supply can read VBUS high
  without charging. Don't relax its entry or recovery to fix a symptom. Before adding any periodic write, wake or
  reading, check it against low, dead and overdischarge (`design/power-lifecycle.md`).
- PWR_EN switches VSYS and 3V3_SW. Write it only through `pwr_en_write()`, which soft-starts the rise because
  3V3_SW's capacitance shares charge with the MCU rail and can dip under the brown-out level. It also closes the
  charger's only full path into the cell, so it is held on while USB reads high (`charge_hold`). Brown-outs at the
  auto-off display flash are an open investigation (`design/plans.md`).
- A radio start can hang in libphy after a brown-out. `diag.c` aborts it after 6 s, and `s_rec_*` in `main.c`
  escalates over repeated faults (see the comment block there).
- Light sleep with BLE running has hung buttons. USB power holds its own no-light-sleep lock (`usb_lock_update`)
  because IDF's `CONFIG_USJ_NO_AUTO_LS_ON_CONNECTION` let the USB port die; leave that option off.
- Only IO0-IO7 can wake from deep sleep. `VBAT_SENSE` reads VSYS, not the cell, so the battery level is an estimate
  built from readings (`design/power-lifecycle.md`).
- The displays and LED chain lose their state when their rails drop.

## Architecture

`main.c` is the game, the power states and the game loop in `app_main`; nearly everything runs on that loop,
including `mesh_tick`, `ftm_tick` and the flash logs. The other tasks are the NimBLE host (`ble.c` queues writes
and frames for the loop to take) and the audio task. Power has two axes: the saved choice (`intent_t`: on, off,
shipping) and what it is doing (`pwr_t` plus the deep sleeps); any reset returns to the choice.

All state moves between buttons as events (`design/event-sync.md`): each button logs its own in the timeline ring
(`tlog.c`), every event crosses every link once in order per origin, and page actions are events too. Durations are
timed on the button's own clock; network time only places events. Open: event lists can have holes after a
catch-up burst (`design/notes/event-gap-2026-12-14.md`).

## Things that must change together

A stored or logged field never changes meaning. "Change the default" means `config_defaults()` only, since saved
settings, timeline SETTINGS events and page copies record what a button had.

- `config_t` (`config.h`) is also the BLE config characteristic. Bump `CONFIG_VERSION` on any change and add the
  migration in `config.c`. Mirror it in `docs/index.html` (`CONFIG_VERSION`, `CONFIG_LEN`, `configOk`) and
  `design/ble-protocol.md`.
- Event types: the `EV_*` enum in `main.c` and `EV` in `docs/index.html` (with `timeline.js`). `PROTO_VERSION`
  (`main.c`) and `FRAME_VERSION` (`mesh.c`) change with the page. An event is at most `TLOG_PL_MAX` (100) bytes.
- `docs/demo.js` re-implements the game rules and event logging for the demo; keep it in step with visible changes.
- `synth.c`, `sounds.c` and `adpcm.c` must stay free of ESP-IDF headers (the PC tools compile them);
  `tools/make_test_audio.py`'s encoder must stay bit-exact with `adpcm.c`. Note sequences are read in place while
  playing, so they must be static.
- `partitions.csv` offsets are hardcoded in `tools/audio_flash.py`.
- `diag.c`'s record layout and `tools/diag_read.py`.
- `docs/sw.js` lists the files to cache for offline use: add new page files there and bump `CACHE`.

The app version is the commit hash from `git describe --always --dirty --abbrev=10 --exclude=*` (never a tag), set in
`CMakeLists.txt` and refreshed by `tools/build_version.py`.

## Repo rules

- Never commit the Windows username or absolute user paths; use relative paths or `%USERPROFILE%`. Local one-off
  files live in `%USERPROFILE%\button\`.
- Git tags are kept. `design/notes/` entries are kept as found.
- Only website files go in `docs/` (GitHub Pages). The deployed branch is the user's setting, not necessarily `main`.

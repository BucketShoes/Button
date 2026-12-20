# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

A LARP capture point: ESP32-C6 firmware in C on **ESP-IDF 5.5.1 (not Arduino)**, a Web Bluetooth control page in
`docs/` (published by GitHub Pages), a KiCad 10 board in `pcb/` and a case in `case/`. `README.md` is the public
front page; [INDEX.md](INDEX.md) says which Markdown file holds which kind of information and which section a new
note belongs in. Read it before adding to `design/`.

## Commands

PlatformIO, via the pioarduino platform (pinned in `platformio.ini`). On Windows `pio` is usually not on PATH:
use `%USERPROFILE%\.platformio\penv\Scripts\pio.exe`, from PowerShell.

- Build: `pio run`
- Upload: `pio run -t upload --upload-port <port>`. Only to a port the user named; never pick or guess one.
  Upload goes through `tools/flash_logged.py`, which logs every attempt to `%USERPROFILE%\button\flash-log.csv`.
- Upload to every connected button: `pio run -e button -t upload_all` (Espressif VID ports above
  `custom_upload_all_min`; `UPLOAD_ALL_DRY=1` prints the ports only).
- Serial log: `pio device monitor --port <port>` (RTS/DTR are left released on purpose: asserting them resets the C6).
- After editing `sdkconfig.defaults`, delete the generated `sdkconfig.button` so it is regenerated.
- Control page locally: `py -m http.server 8765 --bind 127.0.0.1 --directory docs`, then `?demo` for five simulated
  buttons with no hardware.
- Sounds on a PC, with the firmware's own synth (host GCC):
  `gcc -O2 -std=c11 -Wall -ffp-contract=off -Isrc src/synth.c src/sounds.c tools/render_sounds.c -lm -o build/render_sounds.exe`
- ADPCM encoder/decoder bit-exactness: `gcc -O2 -Isrc tools/adpcm_check.c src/adpcm.c -o build/adpcm_check.exe`,
  then `build\adpcm_check.exe audio\test_audio.bin audio\test_audio.wav`.
- Bench scripts (USB and BLE, by serial number or BLE name): see `tools/bench/README.md`. `dumpall.py` reads
  everything off USB-connected buttons into `dumps/`; `tools/diag_read.py` decodes the diag record.

There is no unit-test suite; changes are checked on buttons, in the demo, or with the PC renders above.

## Architecture

**Firmware (`src/`).** `main.c` is the game: modes, hand controls (documented in its header comment), power
states, battery levels, sleep, and the game loop in `app_main`. Almost everything runs on that one loop:
`mesh_tick`, `ftm_tick`, the timeline, the scan log. Separate tasks are only the NimBLE host (`ble.c`, which queues
writes and frames for the loop to take with `ble_poll`/`ble_poll_event`) and the audio task (`audio.c`, rendering
10 ms blocks to I2S PDM). Pins are in `board.h`, matching `design/hardware.md`.

**Network.** Buttons link to each other over BLE Coded PHY (`ble.c` carries frames, `mesh.c` does the rest). All
state moves as events (`design/event-sync.md`): each button logs its own in the timeline flash ring (`tlog.c`), and
every event crosses every link once, per origin in its own order, with a heartbeat carrying network time. Page
(admin) actions are events too, entering at the connected button. `scan.c` reports BLE devices heard, `ftm.c`
ranges nodes with Wi-Fi FTM in time slots for the map, `slog.c` keeps a raw debug scan log in its own partition.
`diag.c` keeps fault records in RTC RAM and NVS; `stats.c` counts radio and awake time.

**Formats shared across files.** These must be changed together:
- The settings struct (`config.h`) is also the BLE config characteristic: packed, little-endian, `CONFIG_VERSION`
  bumped on any change, and mirrored in `docs/index.html` (`CONFIG_VERSION`, `CONFIG_LEN`, `configOk`) and
  `design/ble-protocol.md`. Saved and logged fields keep their meaning: change defaults in the defaults, never
  redefine a stored field.
- Event and characteristic layouts: `mesh.c`/`main.c`, `docs/index.html` and its modules, `docs/demo.js` (a rough
  copy of the firmware's game rules and event logging), and `design/ble-protocol.md`.
- `synth.c`, `sounds.c` and `adpcm.c` are plain C with no ESP-IDF, so the PC tools build the same code. Keep them
  free of IDF headers. `tools/make_test_audio.py`'s encoder must stay bit-exact with `adpcm.c`.
- Flash layout in `partitions.csv`; `tools/audio_flash.py` hardcodes the audio partition's offset and size.

**Build version.** The app version is `git describe --always --dirty --abbrev=10 --exclude=*` (commit hash, never a
tag), set in `CMakeLists.txt`; `tools/build_version.py` forces a reconfigure when it changes. The page shows it with
the start of the ELF hash.

**Control page (`docs/`).** `index.html` holds most of the page; `timeline.js`, `battery.js`, `locate.js`, `map.js`
and `slog.js` are its parts, `demo.js` the demo mode. `sw.js` caches the files for offline use (network first) and
lists them in `FILES`: a new file needs adding there. Only website files go in `docs/`.

## Repo rules

- Never commit anything holding the Windows username or an absolute user path; use relative paths or
  `%USERPROFILE%`. Local one-off files (flash log, bench logs) live in `%USERPROFILE%\button\`.
- Git tags in this repo are kept; never clean them up.
- `design/notes/` are dated investigation logs, kept as found.

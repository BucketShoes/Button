# Bench tools

Scripts for getting at a button from a PC, over USB or over BLE. BLE matters when the USB port is dead (the PC
marked it as failed, or the console stopped): every button can still be read, set, restarted and USB-debugged over
BLE.

Needs Python with `pyserial` and `esptool` (USB), and `bleak` (BLE). BLE scripts find a button by its BLE name
(`Button-3D42`, or the name it was given). USB ports are found by USB serial number (the chip's base MAC),
never by a guessed COM port.

| script | what it does | built for |
|---|---|---|
| `dumpall.py [usb serials...]` | everything off each USB-connected button (no arguments: every Espressif port), in parallel, into `dumps/<id>-<date>-<time>/` in the current folder: LP RAM first (the diag record, survives esptool's reset), the whole flash, and cut from it by its own partition table (any board) nvs, scan log, watchdog dump, core dump, timeline, with `diag.txt` and `timeline.txt`. Read-only; resets each button twice | catching start-up and brown-out faults before the rings wrapped |
| `dumpall.bat [usb serials...]` | `dumpall.py` from a double-click, into `%USERPROFILE%\button\bench\dumps` (the repo's `dumps\` if that folder doesn't exist); pauses at the end | the same |
| `tl.py <flash700.bin>`, `tl.py --part <timeline.bin>` | the timeline partition as text (`dumpall.py` runs it on `timeline.bin`) | the same |
| `bleslog.py <name> <out dir> [last N sectors]` | downloads the scan log over BLE, as the page's Download does, into `<out dir>/scanlog.bin` laid out like the flash partition | trackers on the map, without USB |
| `state.py names...` | the state characteristic: uptime, restarts, reset reason, power, USB | checking for crash restarts |
| `stats.py <name>` | characteristic 8: light-sleep and radio stats since start, per set (on, auto-off, off, phone/USB). A set's totals are added when the mode changes, so the current set's are as of its start | the sleep checks |
| `cfgread.py names...` / `cfgset.py <name> <scan flags> [wifi power]` | read the settings / change the scan flags (1 scan, 2 report, 4 FTM, 8 light sleep while on) and, given, the Wi-Fi power in 0.25 dBm (8 = 2 dBm, the lowest; config version 8 on). The read-back can come before the button has applied it; read again | switching modes for comparisons |
| `cmd.py <name> <hex>` | writes any command (op byte first, `design/ble-protocol.md`) | general |
| `usbdbg.py <name> [sub [args hex]]` | op 26 and characteristic 11: the USB block's state (pad, pulls, clock, whether the PC is sending frames) and setting its parts one by one | finding what brings back a port the PC marked as failed, without a replug |

## Not in the repo

`%USERPROFILE%\button\bench\` on the main bench PC holds one-off scripts, logs and dumps (its own README lists them)
and the watchers: `sup.py <usb serial> <name> [--flash --init <cmd> --proj <worktree>]`, one per button. A watcher
holds that button's USB port, logs the console to `logs\<name>.log` with host time, re-sends `--init` once a minute
and after each restart, sends the text of a `cmd_<name>` file as a serial command, and with `--flash` writes the
worktree's build once at its start. Watchers may already be running: check before opening a port or starting another.

- A core dump needs the ELF of the firmware that wrote it, named by the start of its ELF hash (in the dump and in
  the flash log). Copy `.pio/build/button/firmware.elf` aside before rebuilding when buttons run it.
- Flashing a new image, or Defaults, clears the diagnostics: dump first.
- The timeline can be wiped over USB: the console line `wipe` erases it and restarts the button. Send it to every button
  in the same moment, or one that still has its copy fills the others in again. Dump first.

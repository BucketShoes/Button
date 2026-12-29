# Firmware update over Bluetooth

The page `docs/update.html` writes a new firmware to a button, with no cable. How it works and why; the byte layouts are
at the end.

## How it goes

1. **File:** every build leaves one for its board in `update-files/` (`button-<board>-<version>.bin`, `tools/loader.py`).
   The page reads the board and version from it.
2. **Into the loader:** the page asks the button to restart into its update loader, a small firmware of its own
   (`loader/`) in the `loader` partition. The button leaves the game and the network, and shows up as a new device,
   "Update 059A".
3. **Write:** the loader checks the start of the image, then writes it over the app and checks the whole (its SHA-256).
4. **Trial:** the new app starts. Once its radio has been up for 10 s (`src/update.c`), or if it goes into deep sleep by
   itself before that, it's kept. Any reset before then starts the loader instead.

There's one app slot, so there's no old app to go back to: from the first block written until the new image is whole, the
button only has the loader. What can go wrong:

| | |
|---|---|
| Wrong file (another board or chip, or not this firmware) | refused before anything is erased; the old app is still there |
| The link goes, or power goes, part way | the loader starts every time until an image is written whole |
| The new firmware crashes within its trial | the loader starts, and takes another image |
| The new firmware runs 10 s but its Bluetooth or page command is broken | it needs a USB flash |
| Nobody connects to the loader for 3 min | it starts the app, if there's a whole one (one that crashed in its trial gets another trial) |

A button with no whole app and nobody connecting, on a battery, deep-sleeps after those 3 min; a lid press or USB
appearing starts the loader again. The loader reads the battery once, before its radio starts: under 3.5 V without USB,
or under 3.3 V at all, it doesn't start the radio, but goes to the app (which looks after a low battery), or without one
sleeps (under 3.3 V, until USB appears, and on USB it looks every 15 min). The app refuses to go into the loader at a
low battery without USB, or a dead one. On USB without an app it goes on waiting, starting again every 3 min to read the
battery, as USB power being there doesn't mean it's enough. Boards that can't sense USB or their battery stay in the
loader, awake, until they have an app.

The status LED blinks in the loader (b43's red one inside the case, the XIAO's user LED): slowly while waiting, fast
while connected.

## What's kept

Settings, the unit's hardware record, the line and the place (NVS), the timeline and the scan log. As after a USB flash,
new firmware starts the game fresh, comes up on, and clears the crash diagnostics (dump them first if they matter). The
loader keeps off the app's RTC RAM.

## Who can

Anyone in Bluetooth range, as with every other command: there's no pairing, PIN or signature. The checks are against
mistakes only.

## Why a loader

Wi-Fi and BLE fill most of the image, so two app slots of a useful size don't fit in 4 MB beside the logs. Both flash
sizes work the same way (2026-12-25). The loader is BLE only and about 500 KB of its 640. It can only be replaced over
USB, so it does as little as possible.

It has its own Bluetooth address (the app's with one byte changed and the static random bits set, the last two bytes
kept). Phones remember a device's services by its address, and would look for the app's in the loader. That's why the
page asks to pick a device a second time.

## Partitions

`partitions.csv` and `partitions_4mb.csv`: `otadata` (0x10000), `loader` (0x20000, 640 KB, the factory app), `app`
(0xC0000: 2.3 MB on 8 MB boards, 1.75 MB on 4 MB ones). The bootloader starts the app that otadata names, and the loader
when it names none or that app's trial failed. A USB upload writes the bootloader, table, otadata (naming the app), loader
and app.

Going to these tables from the ones before 2026-12-25 takes a USB upload, not an erase: every other partition is where it
was. The timeline doubled to 256 KB; the firmware sees that the ring was another size and starts it empty.

## Build

`tools/loader.py`, in every env: builds `loader/` when something it's made of changed (`.pio/ldr/`), adds it and otadata
to what Upload writes, and copies the image to `update-files/`. The loader's settings are `loader/sdkconfig.defaults`.

An image says which board it's for in `update_desc_t` (`src/update_desc.h`), at byte 288. The board is `BOARD_ENV`
(`src/board.h`), which tells the DevKitC-1 from the DevKitM-1.

## Protocol

**Into the loader:** command 27 with the bytes `LOAD` to characteristic 4 of the button itself (never through the
network). Characteristic 9's text has the board, the loader's version (`-`: none) and the node id as its lines 4 to 6.

**The loader's service** is `5c0b0020-7a1e-4d2b-9f3a-6b1e2d3c4f50`, advertised on 1M. Integers are little-endian.

| Characteristic | | |
|---|---|---|
| 0x21 info | read | text, one a line: board, node id, loader version, app version (`-`: no whole app), app state (`ok`, `crashed` in its trial, `none`), app partition bytes, this link's MTU |
| 0x22 control | write, read, notify | written: 1 begin + u32 image bytes; 2 stop; 3 start the app. Read or notified: the status |
| 0x23 data | write without response | u32 offset, then the bytes there |

**Status** (16 bytes): u8 state (0 idle, 1 starting, 2 receiving, 3 checking, 4 done, 5 failed), u8 error, u8 resend,
u8 there's a whole app, u32 image size, u32 the next offset wanted, u32 bytes written to flash. Notified at every 4 KB
written and every change.

Errors: 1 not this firmware, 2 another chip, 3 another board, 4 size, 5 flash, 6 the finished image's check, 7 stopped or
the link went, 8 no data for 20 s.

Send data only in state 2, in order, and at most 24 KB past "written" (the loader's buffer is 40 KB). When `resend` changes, a
chunk was missed or didn't fit: go on from "next". When done, the loader restarts by itself.

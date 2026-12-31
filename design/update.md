# Firmware update over Bluetooth

The page `docs/update.html` writes a new firmware to a button, with no cable. How it works and why; the byte layouts are
at the end.

## How it goes

1. **File:** every build leaves one for its board in `update-files/` (`button-<board>-<version>.bin`, `tools/loader.py`).
   The page reads the board and version from it.
2. **Into the loader:** the page asks the button to restart into its update loader, a small firmware of its own
   (`loader/`) in the `loader` partition. The button leaves the game and the network, and its name becomes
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
| Nobody connects to the loader for 3 min | it starts the app if there's a good one, else it switches off |

The page takes any number of buttons, each added by one pick in the browser's chooser, and updates them side by side.
Each goes through 7 steps: connect, restart into the loader, connect to the loader, write, check, start the new firmware,
connect and confirm its version. They run by themselves from the pick on (or from Update, with "as soon as it's added"
off), or one at a time with the "Only step ..." button (checking and starting go with writing: the loader does them by
itself). A button is only sent into the loader once there's a file that fits it. If the link drops while writing, the
page reconnects by itself for a minute and starts the image again.

The page asks before writing a firmware built before the one that's there (by the build times in the two), and before a
Stop that would leave a firmware or loader half written. It says when a button in its loader has no whole firmware.

So nobody has to look after a button in the loader. Left alone for 3 min it's back to normal, or, part written, off
(deep sleep). A lid press or USB appearing starts the loader again for another 3 min. An app that was reset during its
trial counts as not good here, or the two could go round and round until the cell is flat.

**Without the page:** the displays say "bLE" "OtA" in the loader. Holding the lid (or BOOT) for 3 s leaves it at once:
"APP" and it starts the app, also one that was reset during its trial, or "oFF" and it switches off when there's no
whole one. It acts when the lid is let go.

**Battery:** read once, before the radio starts. Under 3.5 V without USB, or under 3.3 V at all, the radio isn't
started: it goes to the app (which looks after a low battery), or without one says "bAtt" "Lo" and sleeps. From a dead
cell only USB appearing wakes it, and on USB it looks every 15 min, as USB power being there doesn't mean it's enough.
Once started it keeps going, so an update isn't lost to a dip, for at most 30 min whoever is connected. The app refuses
to go into the loader at a low battery without USB, or a dead one.

Boards with no lid to wake them (the XIAO, the DevKits) can't switch off: they stay in the loader, awake, until they
have an app. Holding BOOT for 3 s starts it.

The status LED blinks in the loader too (b43's red one inside the case, the XIAO's user LED): slowly while waiting, fast
while connected.

## Data partitions

The page can also have the loader read data out: the timeline and the crash dumps as they are in flash, the RTC memory
(16 KB: the latest starts, faults, wakes and power changes; `tools/diag_read.py` reads it), the raw image (the whole
flash and the RTC memory, with the files `tools/bench/dumpall.py` makes, in a zip), and the scan log (saved as the control page's own
download is, `design/logging.md`, but several times faster, or so it should be) and write a sound clip into the audio
partition (the `.bin` from `tools/make_test_audio.py`, given as a file). Alone, or before a new firmware in the same visit;
with no firmware to write, the loader starts the app again after. `PARTS` in `loader/src/main.c` says which partitions may
be read or written; never the app's, the loader's or otadata.

The scan log is read raw and put in order by the page. The loader doesn't know the network time, which turns the log's
times into clock times, so the page takes it from the app before the restart. The clip is checked by CRC once written, and
its first 4 bytes go in last, so one that was cut off isn't played.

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

It has the app's Bluetooth address, so the device the browser was given for the app reaches the loader too, and one pick
does for the whole update. Phones remember a device's services by its address, so the two have the same GATT table, from
one header (`src/gatt_table.h`): the app's service, then the loader's. The app answers "app" at the loader's info and
refuses the rest; the loader drops whoever uses the app's service (the control page, reconnecting by itself, would keep
the update page out: the loader takes one connection). A phone that remembers a button from before it had this table may
need its Bluetooth turned off and on once.

Loaders from before 2026-12-30 have an address of their own, and the page asks to pick "Update ..." as well. The app
tells which kind it has from the loader's image (`LOADER_DESC_MAGIC` at byte 288). 
**Replacing the loader:** the app writes it (from 2026-12-30; `src/update.c`), given the build's
`loader-<board>-<version>.bin` on the same page, alone or along with a firmware. The firmware runs on meanwhile, so the
page does it before the restart into the loader, or after the update if only the new firmware can. The app has no buffer
for it: each chunk goes from the Bluetooth buffers to the flash as it comes, sectors erased as they're reached, so the
page keeps within 4 KB of what's written. Nothing starts from that partition meanwhile (the app refuses while it's on
trial itself, when a reset would). The image's first byte goes in last, once the rest is there, and the whole is then
checked: one that was cut off is never taken for a loader, and the app won't restart into it. A USB upload writes it too.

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

**Into the loader:** command 29 with the bytes `LOAD` to characteristic 4 of the button itself (never through the
network). Characteristic 9's text has the board, the loader's version (`-`: none), the node id, and 1 if the loader has the app's address (else 0) as its
lines 4 to 7.

**The loader's service** is `5c0b0020-7a1e-4d2b-9f3a-6b1e2d3c4f50`, advertised on 1M. Integers are little-endian.

| Characteristic | | |
|---|---|---|
| 0x21 info | read | text, one a line: board, node id, loader version, app version (`-`: no whole app), app state (`ok`, `crashed` in its trial, `none`), app partition bytes, this link's MTU, why the loader started (`esp_reset_reason()`: after a failed trial, what reset the app; from 2026-12-29), 1 (it has the app's address; from 2026-12-30), when the app was built, the partitions it reads and writes (`42r:2097152 40w:1048576`: hex subtype, r, w, bytes). From the app, which has this characteristic too: `app` |
| 0x22 control | write, read, notify | written: 1 begin + u32 image bytes; 2 stop; 3 start the app; 4 read: u8 partition subtype, u32 offset, u32 bytes, and from 2026-12-31 (info lists `lz` after the partitions) u8 1 for packed; 5 write a partition: u8 subtype, u32 bytes, u32 CRC-32, then as an image. Subtypes beside the partitions': 0xF0 the whole flash, 0xF1 LP RAM (16 KB), both only to read. Read or notified: the status; notified for a read: 0x80, u32 offset, bytes; 0x83, u32 offset, u16 packed length, u16 where in it, bytes (a 16 KB block packed, `src/lz.h`: LZ4's block format, sent when it's shorter); 0x82, u32 offset, u32 bytes that are all 0xFF; 0x81, u32 offset reached (all ones: refused) |
| 0x23 data | write without response | u32 offset, then the bytes there |

**In the app** the same three characteristics write the loader: info reads `app`, the loader partition's bytes and the
link's MTU, one a line. Begin is 1, u32 image bytes, then the image's 32 bytes at 288 (that it's a loader, and for which
board). At most 4 KB past "written". Error 9: the app is on trial, try again in a few seconds.

**Status** (16 bytes): u8 state (0 idle, 1 starting, 2 receiving, 3 checking, 4 done, 5 failed), u8 error, u8 resend,
u8 there's a whole app, u32 image size, u32 the next offset wanted, u32 bytes written to flash. Notified at every 4 KB
written and every change.

Errors: 1 not this firmware, 2 another chip, 3 another board, 4 size, 5 flash, 6 the finished image's check, 7 stopped or
the link went, 8 no data for 20 s.

Send data only in state 2, in order, and at most 24 KB past "written" (the loader's buffer is 40 KB). When `resend` changes, a
chunk was missed or didn't fit: go on from "next". When done, the loader restarts by itself.

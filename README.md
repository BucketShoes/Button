# Capture button

A capture point for LARP battle games, made for [Battlecry LARP](https://battlecrylarp.org). Two teams fight
over a hand-sized button. To take it you hold its lid down for a few seconds, which is long enough
for an enemy nearby to hit you first. The button shows who owns it with a ring of team-coloured
lights, and can run a clock for each team, like a reverse chess clock: whoever owns it longest wins.

We used to mark points with scrunchies or flags on a pole, or with a chess clock, which needed a ref
standing next to it holding up a flag so players could see the score from a distance. The button lights
up for itself, and a capture takes a deliberate hold rather than the instant slap of a chess clock.

<p align="center"><a href="https://bucketshoes.github.io/Button/"><b>Open the control page</b></a>
&nbsp;·&nbsp; <a href="https://bucketshoes.github.io/Button/?demo"><b>Try the demo</b></a> (no hardware needed)</p>

The control page runs in Chrome on a phone and talks to the buttons over Bluetooth. From it a ref can see every
button at once, pause and resume the whole game, adjust clocks and change settings. The buttons work
fine without it. **The demo** runs five simulated buttons in your browser, with clocks ticking and captures happening
by themselves. Every control works on them, so open a button's settings and try things out.

| | |
|---|---|
| ![Assembled button, lid on](docs/images/assembled.jpg) | ![Board, lid and shell as they arrive from JLC](docs/images/parts-from-jlc.jpg) |
| Assembled, lid on (displays off) | Board, lid and shell as delivered by JLCPCB / JLC3DP |
| ![KiCad render of the board](docs/images/pcb-render.png) | ![Section through the case](docs/images/case-section.webp) |
| The b43 board (KiCad) | Case section: lid, return spring and pushers over the shell |

Photos of it powered on don't come out: the displays and charge LED blow out, so the photos above show it off.

## Contents

- [What's in it](#whats-in-it)
- [How it plays](#how-it-plays)
- [The control page](#the-control-page)
- [Building one](#building-one)
- [Building the firmware](#building-the-firmware)
- [What's in this repo](#whats-in-this-repo)
- [Licence](#licence)

## What's in it

- **ESP32-C6** module, two 4-digit 7-segment displays (one per team), 8 WS2812 LEDs in a ring,
  three switches under the lid, a speaker, USB-C charging and an 18650 cell.
- A **3D-printed case**: a translucent lid that presses the switches through printed pushers, over a shell
  that holds the board with a twist-lock. The shell is JLC3DP's 9600 white resin, thin enough that the
  LEDs glow out through its sides. The lid is 8001 clear resin: without any smoothing treatment it's a little
  diffuse, but the large displays read easily through it.
- **Firmware** in C on ESP-IDF, with a Bluetooth LE protocol for the control page.

## How it plays

The full details are in the [user guide](design/user-guide.md).

- **Capture:** hold the lid for the hold time (3 s by default). The ring fills step by step in the capturing team's
  colour, with a build-up sound that ends exactly at the capture. Let go early and nothing changes.
- **Modes:**
  - **teams only:** the ring just shows who owns it;
  - **one timer:** one clock runs for whoever owns it, and whoever owns it when the clock runs out wins;
  - **two timers:** a clock per team, like a reverse chess clock.

  Clocks count down or up, and the numbers can be hidden from players.
- **Holding on** past the capture pauses the button (about 8 s), resets it (about 13 s) and turns it off (about
  18 s), with sounds and the ring counting each one in. So a ref can run it with no phone at all.
- **Lines** (tug-of-war, forge-a-path): buttons set up in a row, where a team can take a button only next to one it
  already owns. A line can be set up from the page, or by holding several buttons together until they reset.
- **The buttons network themselves** over Bluetooth LE, on the long-range Coded PHY. A phone connected to any one
  button sees and controls all of them, and they keep one shared clock.
- **Sounds:** a medieval set (synthesised drums, horns and bells) or a sci-fi set.
- **Power:** it turns its lights off after an hour untouched (auto-off) but stays in the game, and turns off after
  two. A tap brings it back from auto-off; once it's off, a press shows the battery and two more turn it on. It looks after its own cell: warning when low, sleeping when dead, cutting out before
  overdischarge. A triple tap shows the battery.

## The control page

<https://bucketshoes.github.io/Button/> (or [the demo](https://bucketshoes.github.io/Button/?demo)). It uses Web
Bluetooth, so it needs:

- **Android:** Chrome;
- **a computer:** Chrome or Edge;
- **iPhone:** the Bluefy browser app (in the App Store), because no other iPhone browser has Web Bluetooth.

It can be installed as an app, and works with no internet once it has been opened once, which helps at game sites
with no reception. From it you can see every button, pause and resume the whole game, play a whistle on every
button, set owners and clocks, set up lines, and change any button's settings. See the
[user guide](design/user-guide.md#control-page-web-bluetooth) for all of it, and
[`design/ble-protocol.md`](design/ble-protocol.md) to write your own controller.

## Building one

Everything was ordered from JLC: the board assembled by JLCPCB, and the case printed in resin by JLC3DP.

- **Every assembled part has an LCSC part number** in the board file (`LCSC Part #`), so the BOM and placement files
  in [`pcb/production b43.zip`](pcb) go straight into a JLCPCB assembly order. They're mostly basic and
  promotional parts, so the extended-part fees stay low.
- **Some soldering is still needed.** JLC wouldn't place the 8 WS2812B LEDs: they're moisture class MSL 5a,
  even though they're listed as available for economic assembly. The 18650 holder on the back and any external
  wires (speaker, pedals, LED strip) are also hand-soldered.
- **A pouch cell instead of the 18650** works fine, but connect it through a plug (JBAT1 takes a 2-pin PH 2.0
  connector) rather than soldering it straight on. The ESP is always powered from the cell, so a hard-wired cell
  leaves no way to power-cycle a stuck button.
- **Order the case** from [`case/larp-v43 print.step`](case): the shell (and sleeve) in 9600 white resin, the lid in 8001 clear resin, untreated.
- **Flash the firmware** over USB-C (see below), then connect from the control page.
- **Before ordering**, read [`design/next-revision.md`](design/next-revision.md): the first articles showed fit,
  spring and rattle problems in the case, and a few board changes.

### Opening the board in KiCad

[`pcb/`](pcb) has the schematic, board, project libraries (`LARP.kicad_sym`, `LARP.pretty`), design rules and
Fabrication Toolkit settings. It needs KiCad 10.

- **3D models:** the EasyEDA/LCSC models aren't in the repo, because their redistribution terms are unclear. Fetch them with:

  ```
  pip install easyeda2kicad
  python tools/fetch_3d_models.py
  ```

  The script puts each model where the board expects it, and checks it against [`pcb/models.sha256`](pcb/models.sha256), the exact files
  the board was designed with. The board file and gerbers don't depend on them; only the 3D view does.
- **Schematic:** it matches the b43 board, except that USBC1 uses a different 16-pin USB-C footprint on the board.
  The mounting holes and a net tie are on the board only.
- **How the files were made:** scripts generated the KiCad files with the parts and nets but no layout. The
  layout was then done by hand in KiCad, and later tweaks were a mix of KiCad edits and direct edits to the files,
  so the files here, not the scripts, are the source.

## Building the firmware

The firmware is C on **ESP-IDF 5.5.1**, built with [PlatformIO](https://platformio.org) (the pioarduino platform 55.03.31,
which brings its own ESP-IDF; nothing else to install).

1. Install VS Code and its PlatformIO extension, then open this folder. The first build downloads the toolchain,
   which takes a few minutes.
2. Plug the board in by USB-C and pick its port in the status bar.
3. Run the PlatformIO **Upload** task. The ESP32-C6's native USB usually just works, but not on every module. If it won't
   connect, or keeps dropping out, power it fully down first: take out the 18650, or unplug the pouch cell. Then hold
   BOOT (inside the case) while plugging in USB, and upload. That keeps the chip in its bootloader. On USB alone the
   power peaks at startup can reset the chip in a loop, and BOOT stops the loop long enough to flash.
4. Open the control page and connect. Settings (name, mode, durations, colours and so on) are set from the page and
   saved on the button, so there's nothing to configure in the code.

From a terminal: `pio run -t upload --upload-port <port>`, then `pio device monitor --port <port>` for the serial log
(a status line every second and an event log). On Windows `pio` usually isn't on PATH; it's
`~\.platformio\penv\Scripts\pio.exe`.

Each board has its own PlatformIO env: `button` (this board), `xiao_c6`, `devkitc_c6` and `devkitm_c6`
(`pio run -e xiao_c6 -t upload ...`). The other boards run as network nodes, with what they have of the button's
parts; see `design/hardware.md`, "Other boards".

Chip options are in `sdkconfig.defaults`, then the env's `boards/<board>.defaults`; delete the generated
`sdkconfig.<env>` after editing either.
The flash layout is in `partitions.csv` (8 MB): the update loader, the app, a 1 MB `audio` partition, the 2 MB scan log,
the timeline ring and the core dumps. 4 MB boards use `partitions_4mb.csv`.

After one USB upload, a board can be updated over Bluetooth: open the [update page](docs/update.html) and pick the file
the build left in `update-files/` (`design/update.md`).

<details>
<summary>Optional: a music clip</summary>

The `audio` partition can hold a clip of about 40 s, played from the page with the "Music clip" sound. It was added as a
speaker test, and the button works fine without it. Upload leaves it alone unless `custom_audio` in `platformio.ini` says otherwise:
`upload` also writes `audio/test_audio.bin`, and `erase` blanks it. Set it back to `keep` afterwards, because the clip makes uploads slow.

To make the clip from any MP3 (`transcode.ps1` uses Windows' own decoder, so no ffmpeg is needed):

```
powershell -File tools\transcode.ps1 -Src "song.mp3" -OutDir <dir> -OutName music.wav
python tools\make_test_audio.py <dir>\music.wav audio\test_audio.bin
```

`make_test_audio.py` (needs numpy) takes the first 40 s, downmixes it to mono and normalises the level (see
`--help` for the start point, codec, high-pass and compression). It also writes `audio/test_audio.wav`, the exact
samples the button plays, for listening on a PC. The format is 4-bit ADPCM, mono at 32 kHz, with a 16-byte header.
</details>

## What's in this repo

See [Documatation index](INDEX.md) for more detailed list of documentation/markdown files to know whats worth reading.

| Where | What |
|---|---|
| [`src/`](src) | Firmware (ESP-IDF via PlatformIO): see [Building the firmware](#building-the-firmware) |
| [`docs/index.html`](docs/index.html) | The control page, served by GitHub Pages ([`demo.js`](docs/demo.js) is its demo mode; [`sw.js`](docs/sw.js) and the manifest make it installable and usable offline) |
| [`docs/update.html`](docs/update.html) | The firmware update page |
| [`loader/`](loader) | The update loader: the small firmware that writes a new one over Bluetooth |
| [`design/user-guide.md`](design/user-guide.md) | The user guide: everything the button and the page do, in detail |
| [`design/ble-protocol.md`](design/ble-protocol.md) | The Bluetooth protocol, if you want to write your own controller |
| [`design/hardware.md`](design/hardware.md) | Pin map, power, displays, LEDs and audio, as built on board b43 |
| [`design/plans.md`](design/plans.md) | What's planned, and what's been decided |
| [`design/`](design) | The detailed designs: network, lines and timeline, power, audio, Wi-Fi (parked) |
| [`design/design-notes.md`](design/design-notes.md) | The original concept notes from the board design (legacy, not updated) |
| [`design/notes/`](design/notes) | Investigation notes: dated logs of faults and field tests, kept as found |
| [`pcb/`](pcb) | KiCad 10 project for board b43, and the JLC production files |
| [`case/`](case) | Case STEP (lid, shell and sleeve, v43) as sent to JLC3DP |
| [`design/next-revision.md`](design/next-revision.md) | **Read this before building your own:** what we'd change after the first boards and cases arrived, and the cost |

## Licence

- **Firmware, control page and tools:** [GPL-3.0-or-later](LICENSE).
- **Hardware (`pcb/`, `case/`) and documentation:** [CC BY-SA 4.0](LICENSE-hardware.md).

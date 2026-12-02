# Markdown index

What each hand-written Markdown file in this repo holds, which sections hold which topics, and which section a new note on a topic belongs in. It does not repeat file contents.

Not indexed: `managed_components/`, third-party components pulled in by the ESP-IDF build (their own READMEs, changelogs and docs).

## Lookup

| Topic | File |
|---|---|
| Project overview, build steps, repo layout | [README.md](README.md) |
| Licence terms for hardware and documentation | [LICENSE-hardware.md](LICENSE-hardware.md) |
| Player and admin behaviour, in detail | [docs/guide.md](docs/guide.md) |
| Bluetooth protocol for writing a controller | [docs/ble-protocol.md](docs/ble-protocol.md) |
| Board b43 pins, nets, power tree, displays, LEDs, audio | [docs/hardware.md](docs/hardware.md) |
| Case and board lessons from the first articles, cost figures | [docs/next-revision.md](docs/next-revision.md) |
| Planned work, decisions, ideas, known fixes | [docs/plans.md](docs/plans.md) |
| Original concept notes (historical) | [docs/design-notes.md](docs/design-notes.md) |
| BLE network design, radio plan, streams, commands | [design/ble-network.md](design/ble-network.md) |
| Power states, battery levels, sleep, wakes, radio-start fault handling | [design/power-lifecycle.md](design/power-lifecycle.md) |
| Start-up fault investigation (results, analysis) | [design/startup-fault-investigation-notes.md](design/startup-fault-investigation-notes.md) |
| How the sounds are synthesised and output | [design/audio.md](design/audio.md) |
| Lines (tug-of-war, forge-a-path) and the event timeline | [design/lines-timeline.md](design/lines-timeline.md) |
| Parked options for Wi-Fi and remote access | [design/wifi.md](design/wifi.md) |
| This index | [INDEX.md](INDEX.md) |

## Root

### README.md
- **Kind:** project overview; the entry point for the repo.
- **Holds:** what the device is and who it is for; a short summary of play, the control page and power; ordering and assembly notes; KiCad and firmware build steps, including the optional audio clip; a table of repo folders; a licence summary.
- **Sections:**
  - *What's in it*: hardware and firmware in brief.
  - *How it plays*: one-paragraph summaries of capture, modes, holding, lines, networking, sounds and power.
  - *The control page*: browser support and installing it.
  - *Building one*: ordering from JLC, the parts still hand-soldered, pouch cell, case, pointer to the next-revision file.
  - *Opening the board in KiCad*: fetching 3D models, schematic versus b43, how the KiCad files were produced.
  - *Building the firmware*: PlatformIO steps, the command line, the optional music clip.
  - *What's in this repo*: table mapping folders and key files to their contents.
  - *Licence*.
- **New notes:** overview only. Detail goes in the file the table names. A new repo folder goes in *What's in this repo*.

### LICENSE-hardware.md
- **Kind:** licence text summary, nothing about the design.
- **Holds:** CC BY-SA 4.0 for the hardware (`pcb/`, `case/`), the images in `docs/images/`, and the Markdown documentation. It notes that the firmware, control page and `tools/` fall under GPL-3.0-or-later in a separate `LICENSE` file (not Markdown), and that fetched 3D models and KiCad library parts keep their own terms.
- **Sections:** one section.
- **New notes:** none. Not a place for project content.

## docs/ (public: the GitHub Pages site)

### docs/guide.md
- **Kind:** user-facing reference for the button and the control page. Detailed.
- **Holds:** how to use the page; how modes, clocks, holds, idle cues, lines, sounds, LEDs and the music clip behave; the power behaviour a player or ref sees.
- **Sections:**
  - *Control page (Web Bluetooth)*: access and install, iPhone, keep-screen-on, game bar, overview grid, per-button panel and settings, reboot counter, wall clock.
  - *Behaviour*: modes; clocks; face press; hold stages and their timings; idle cues; after reset; lines and forming them without the page; four and triple tap; BOOT; volume and LED brightness; brown-out recovery; display brightness; countdown; sound sets; LEDs; music clip; serial output.
  - *Power*: on and its idle steps; auto-off; turning off; saved power choice; game state; off; shipping; peek; battery levels (low, dead, overdischarge); USB power versus USB data.
- **New notes:** what a player or ref sees, in *Behaviour*; a page feature, in *Control page*; sleep or battery behaviour, in *Power*. Byte-level detail goes in `docs/ble-protocol.md`.

### docs/ble-protocol.md
- **Kind:** wire-protocol reference for anyone writing a controller.
- **Holds:** the two advertising sets and connection limits; the characteristic UUID table; byte layouts for the wake log, link, state and config; command opcodes and sound ids; the network frame format, streams, network time, relaying and phone behaviour.
- **Sections:**
  - *intro*: advertising, PHY and interval requests, how buttons find each other.
  - *Characteristics table*: characteristic numbers and access.
  - *Wake log*: header and entry layout.
  - *Link*: fields of a central's own connection.
  - *State*: byte layout of the state characteristic.
  - *Config*: byte layout of the config characteristic.
  - *Commands*: opcode table, and the *Sound ids* table.
  - *Network*: *Frames*, *Streams*, *Network time*, *Relaying*, *Phones*.
- **New notes:** a new field goes in the matching layout table (Wake log, Link, State, Config). A new opcode goes in *Commands*, a new sound in *Sound ids*. Frame, stream or relay behaviour goes in *Network*.

### docs/hardware.md
- **Kind:** hardware reference for board b43 as fabbed.
- **Holds:** board orientation and coordinates; the ESP32-C6 pin map with nets and the parts on each; chip facts; power tree and charger; display driver protocol and wiring; LED chain and positions; audio path; connectors; differences from the concept netlist; a list of items not yet measured on a real board.
- **Sections:**
  - *Orientation*.
  - *ESP32-C6-WROOM-1-N8 pin map*: the pin table, then *Related chip facts*.
  - *Power*: rails, charger, VBAT sensing, overdischarge backstop, current limit.
  - *Displays*: GN1650 wiring, segment mapping, command protocol.
  - *LEDs*: chain order, positions, data-line parts, the JPXOUT1 link.
  - *Audio*: PDM path, speaker, power headroom, pop and underrun.
  - *Connectors*: pedals, pouch cell, test pads, USB-C.
  - *Differences from the concept design*.
  - *Not yet measured on a real board*.
- **New notes:** a pin or net goes in the pin table; a rail or charger detail in *Power*; a part on a subsystem in that subsystem's section; a change from the concept netlist in *Differences*.

### docs/next-revision.md
- **Kind:** lessons from the first printed case and assembled boards, with cost figures; a to-do list for a next revision.
- **Holds:** cost breakdown for five sets; what worked; lid and shell fit; spring and feel; rattle and sound; PCB retention; small holes; lid optics; size; CAD housekeeping; open questions (battery holder).
- **Sections:** *Cost reference (5 sets)*; *What worked*; *Lid / shell fit*; *Feel / springs*; *Rattle / sound*; *PCB retention*; *Holes / small features*; *Lid optics*; *Size*; *CAD housekeeping*; *Open questions*.
- **New notes:** a fit or mechanical observation goes in the matching section; prices in *Cost reference*; CAD tasks in *CAD housekeeping*; sourcing in *Open questions*.

### docs/plans.md
- **Kind:** running log of finished work, planned stages, ideas and decisions. The file's own rule: newest decisions at the top of their section.
- **Holds:** finished features with pointers to `design/`; numbered next stages; power work still open; player-proximity research notes; one listed fix; smaller ideas.
- **Sections:**
  - *Done*: finished features, each with a pointer to its design file.
  - *Next stages*: 1 timeline and audit log (including rewind during a medical pause); 2 power, part 2; 3 audio; 4 game clock and whistles in the page; 5 the map; 6 quieter network (TX power and coding, link formation, airtime, mobile buttons, other boards as nodes); 7 player proximity.
  - *Parked*: Wi-Fi and remote access.
  - *Power: still open from the first design*: storage charge on USB; tap codes.
  - *Player proximity notes*: rotating addresses, what phones advertise, device names, team affiliation, RSSI and body shielding, magnetic and IR options.
  - *Fixes wanted*: holding to power-off forming a line.
  - *Smaller ideas*.
- **New notes:** a decision or finished feature in *Done*; a new stage item in *Next stages*; a power leftover in *Power: still open*; tracking or proximity research in *Player proximity notes*; a bug in *Fixes wanted*; anything else in *Smaller ideas*.

### docs/design-notes.md
- **Kind:** original concept notes from the board design. The file's header says it is historical and not updated, and points to `guide.md`, `plans.md` and `hardware.md` for later material.
- **Holds:** concept-stage terms, use cases, gameplay ideas, light and sound ideas, power and sleep ideas, other ideas.
- **Sections:** *Status (Nov 2026)*; *Terms*; *Use*; *Gameplay ideas*; *Lights and sound*; *Power and sleep*; *Other ideas raised*.
- **New notes:** none expected. Later material goes in the files its header names.

## design/ (internal, not published)

### design/ble-network.md
- **Kind:** the largest design document. Kept out of `docs/` because that folder is the public site. Covers the button-to-button and admin network over BLE: radio plan, data streams, sync, command delivery, the admin page, airtime figures, a staged build plan, later player tracking, ideas, and open questions.
- **Sections:**
  - *Goals*.
  - *Where the code is now*: a dated snapshot of the firmware and page.
  - *Radio plan*: advertising sets, PHY renegotiation, connection parameters, scanning, who connects, healing, connection count.
  - *Implementation rules*: return-code handling and retries, frame sizes.
  - *Identity*: node ids, neighbour lists, admin origin ids.
  - *Network time*.
  - *State and commands*: the stream table, in-order exactly-once commands, expiry, the timeline stream.
  - *Sync and suppression*: heartbeat and digest, suppression rule, relay tree, fallback, batching, admin links.
  - *Admin page and app*: merging, active and passive links, command failover, auto-reconnect, protocol v4.
  - *Airtime estimates*: a table of radio time per item.
  - *Scaling past 5 buttons*.
  - *Stages*: the numbered build stages.
  - *Player tracking (later stages)*: counts, teams, enrolment, device lists, button GPS.
  - *Ideas: a quieter network*: radio-time numbers, a network-quiet command, known buttons.
  - *Open questions*.
- **New notes:** radio or link behaviour in *Radio plan*; stream or command semantics in *State and commands*; relay logic in *Sync and suppression*; page behaviour in *Admin page and app*; clock rules in *Network time*; new figures in *Airtime estimates* or *Scaling*; unknowns in *Open questions*; untested quiet-network ideas in the *Ideas* section.

### design/power-lifecycle.md
- **Kind:** power design document: the state machine, battery estimation, sleep levels, USB handling, radio-start faults and diagnostics.
- **Sections:**
  - *The two things it tracks*: the saved power choice, and what the button is doing.
  - *States*: a table of each state's peripherals, radio, game and exits.
  - *Battery levels*: the estimator, fast fall for small cells, failed reads, hysteresis, a levels table.
  - *Overdischarge, USB and deep sleep*: cut-out rules, the VBUS "betrayal" case, deep-sleep current, the brown-out detector, shipping drift, what keeps running in deep sleep.
  - *USB: power and data are separate*.
  - *Idle times*: config bytes 42–45.
  - *Not done yet*: network-wide idle rule, shrinking network in auto-off, measuring.
  - *Wake time while on or off (BLE)*: scanning, connections, settling after boot.
  - *Radio-start faults*: the hang, the firmware's response steps, PWR_EN rise handling, the suspected brown-out.
  - *Fault list and core dumps*: the NVS records, decoding tools, the core-dump rule.
- **New notes:** state transitions in *States*; thresholds or the estimator in *Battery levels*; sleep and wake rules in *Overdischarge, USB and deep sleep* or *Wake time*; radio-start fault handling or PWR_EN in *Radio-start faults*; stored diagnostic records in *Fault list and core dumps*.

### design/startup-fault-investigation-notes.md
- **Kind:** working investigation log for the start-up fault, where a switched-off button stops responding or loops. Notes, not a summary.
- **Holds:** how to tell the units apart and read their logs; open items; dated results; analysis of the trigger, stickiness, what clears it, ESP-IDF brown-out handling and PHY calibration; untested ideas.
- **Sections:**
  - *Units and how to read them*: unit identification, JTAG and NVS read procedure.
  - *Open items*: a numbered list.
  - *Results, newest first*: dated entries.
  - *Analysis*: trigger, PWR_EN rise points, the hang, stickiness, what clears it, IDF brown-out handling, PHY calibration, why a radio start fails with PWR_EN off, changes already made in firmware.
  - *Ideas*: recovery options, hardware alternatives, precharge, PWR_EN rise ladder, brown-out-detector measurement, tool bugs, core-dump notes.
- `design/startup-fault-logs/` holds raw dumps and decoded logs. It has no Markdown files, so none are indexed there.
- **New notes:** each new run in *Results, newest first*; interpretation in *Analysis*; untested fixes in *Ideas*; a new item to check in *Open items*; read or decode procedure in *Units and how to read them*.

### design/audio.md
- **Kind:** how the sound is produced: synthesis, mixing, I2S output, power, and why it is built that way.
- **Sections:**
  - *Signal path*: a diagram from the calls in `main.c` through the queue and audio task to the amp.
  - *Slots (synth channels)*: which slot each kind of sound uses.
  - *Notes and instruments*: note format, plain waves, FM instruments, struck-instrument rule, integer and float split, master stage.
  - *Where the sounds are defined*: `sounds.c` for player sounds, `main.c` for admin sounds, the plain-C rule that lets `tools/render_sounds.c` run on a PC.
  - *Power*: amp and PDM switch-off, wake cost, awake periods.
  - *Not done yet*: sound bank, more teams.
- **New notes:** a new slot in *Slots*; synth or instrument behaviour in *Notes and instruments*; a new sound in *Where the sounds are defined*; audio power behaviour in *Power*.

### design/lines-timeline.md
- **Kind:** design for lines (tug-of-war, forge-a-path) and the timeline log.
- **Sections:**
  - *Stages*: a numbered list of three stages.
  - *Time*: the network clock, its survival across sleep, its assumptions, jumps, sync quality.
  - *Lines*: membership, line ids and colours, per-line settings, the capture rule, lockout, displays, denied presses, mode, start owners, leniency toward stale owners.
  - *Forming a line without the page*: holding several buttons, joining feedback, the order check.
  - *Page*: line list and editing.
  - *Timeline*: what is recorded, the ring in flash, the record format, event types, transport and catch-up, the display, rounds.
- **New notes:** time-base rules in *Time*; line rules in *Lines*; forming or join feedback in *Forming a line*; page controls in *Page*; logged events or record layout in *Timeline*.

### design/wifi.md
- **Kind:** option study for reaching the mesh from a phone without a BLE browser. Parked, as the file's title says.
- **Sections:**
  - *Why it's parked*: iPhone via Bluefy, Android, who it would be for.
  - *Constraints that apply to every Wi-Fi option*: mixed content, two pages, HTTP-to-HTTP, captive-portal and offline behaviour, flash and RAM, iPhone hotspot specifics, untested points.
  - *Radio sharing (BLE against Wi-Fi)*: coexistence, priority ranking, access-point duties, station power save.
  - *The options*: A pocket gateway, B phone relay through a server, C moving station on a hotspot, D one SoftAP per button, E SoftAP then station.
  - *Turning it on without a page*: the tap-menu idea.
  - *What it would touch*: firmware, page, server, docs.
- **New notes:** a new option in *The options*; phone or hotspot network facts in *Constraints*; radio coexistence in *Radio sharing*; a way to switch it on in *Turning it on without a page*.

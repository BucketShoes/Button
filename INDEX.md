# Markdown index

The kinds of information each hand-written Markdown file holds, and the section a new note on each kind belongs in. Specifics are left out on purpose, since they change.

`docs/` is published as the website (GitHub Pages). Everything else is only in the GitHub repo. `docs/` holds the website's code and assets, not Markdown.

Not indexed: `managed_components/`, third-party ESP-IDF components.

## Lookup

| Kind of information | File |
|---|---|
| Project overview, build steps, repo map | [README.md](README.md) |
| Licence terms | [LICENSE-hardware.md](LICENSE-hardware.md) |
| Using the button and the control page | [design/user-guide.md](design/user-guide.md) |
| Bluetooth protocol, for writing a controller | [design/ble-protocol.md](design/ble-protocol.md) |
| Board pins, power, displays, LEDs, audio; other boards | [design/hardware.md](design/hardware.md) |
| Build feedback and next-revision items | [design/next-revision.md](design/next-revision.md) |
| Plans, decisions, ideas, known fixes | [design/plans.md](design/plans.md) |
| Early concept notes | [design/design-notes.md](design/design-notes.md) |
| BLE network design | [design/ble-network.md](design/ble-network.md) |
| Power states, battery, sleep, faults | [design/power-lifecycle.md](design/power-lifecycle.md) |
| Start-up fault investigation | [design/notes/startup-fault-investigation-notes.md](design/notes/startup-fault-investigation-notes.md) |
| Sound synthesis and output | [design/audio.md](design/audio.md) |
| Lines and the event timeline | [design/lines-timeline.md](design/lines-timeline.md) |
| Game mechanics nodes could run (ideas) | [design/mechanics.md](design/mechanics.md) |
| All state as events (built) | [design/event-sync.md](design/event-sync.md) |
| Firmware update over Bluetooth | [design/update.md](design/update.md) |
| Wi-Fi and remote-access options | [design/wifi.md](design/wifi.md) |
| This index | [INDEX.md](INDEX.md) |

## Root

### README.md
- **Kind:** GitHub front page; overview for developers.
- **Holds:** project summary; play summary; ordering and assembly; KiCad and firmware build; repo map; licence summary.
- **Sections:** one overview section per kind above.
- **New notes:** overview only. Detail goes in the file the repo map names. A new folder goes in the repo map.

### LICENSE-hardware.md
- **Kind:** licence terms.
- **Holds:** the licence for hardware and documentation; the licence for firmware and tools (in a separate `LICENSE` file, not Markdown); the terms for third-party parts.
- **New notes:** none. Not a place for project content.

## design/

### design/user-guide.md
- **Kind:** guide to the button and the control page, for game admins and players.
- **Holds:** using the control page; how the button behaves during play; power behaviour as seen from outside.
- **Sections:** control page; behaviour; power.
- **New notes:** play behaviour in *Behaviour*; page features in *Control page*; sleep or battery behaviour in *Power*.

### design/ble-protocol.md
- **Kind:** technical reference for writing a controller.
- **Holds:** advertising and connections; characteristics; byte layouts; commands and sound ids; the network frame format.
- **Sections:** the intro, the characteristic table, one layout section per characteristic, commands, network.
- **New notes:** a new field in its layout section; a new command in *Commands*; network rules in *Network*.

### design/hardware.md
- **Kind:** hardware reference for board b43.
- **Holds:** pin map; power; displays; LEDs; audio; connectors; differences from the concept design; items not yet measured; the other boards the firmware builds for.
- **New notes:** a pin or net in the pin map; a power detail in *Power*; a part in its subsystem section; a change from the concept in *Differences*; another board in *Other boards*.

### design/next-revision.md
- **Kind:** build feedback and a list for the next revision.
- **Holds:** cost figures; mechanical feedback; open sourcing questions.
- **New notes:** feedback in its matching section; prices in the cost section.

### design/plans.md
- **Kind:** log of finished work, planned stages, ideas and decisions.
- **Holds:** finished work; planned stages; open power work; research notes; known fixes; smaller ideas.
- **New notes:** a decision or finished item in *Done*; a planned stage in *Next stages*; a known bug in *Fixes wanted*; anything else in *Smaller ideas*.

### design/design-notes.md
- **Kind:** early concept notes from the board design.
- **Holds:** terms; use; gameplay, light and sound, and power ideas; other ideas.
- **New notes:** by the kind of idea, in the matching section.

### design/ble-network.md
- **Kind:** design for the BLE button network (its streams, commands and relaying were replaced by events: see design/event-sync.md).
- **Holds:** goals; radio plan; implementation rules; identity; network time; streams and commands; sync and relaying; the admin page; airtime and scaling figures; build stages; player tracking; ideas; open questions.
- **New notes:** radio in *Radio plan*; streams and commands in *State and commands*; relaying in *Sync and suppression*; page behaviour in *Admin page and app*; figures in the airtime or scaling section; unknowns in *Open questions*; untested ideas in the *Ideas* section.

### design/power-lifecycle.md
- **Kind:** design for power states, battery estimation, sleep and faults.
- **Holds:** power state model; battery levels; overdischarge and USB; idle times; open power work; wake behaviour; radio-start faults; fault records.
- **New notes:** state changes in *States*; thresholds or the estimator in *Battery levels*; radio-start handling in *Radio-start faults*; stored records in the fault-list section.

### design/notes/startup-fault-investigation-notes.md
- **Kind:** investigation log for the start-up fault (a switched-off button stops responding or loops).
- **Holds:** units and how to read their logs; open items; results; analysis; ideas.
- `design/startup-fault-logs/` holds raw dumps and decoded logs. It has no Markdown files, so none are indexed there.
- **New notes:** new results in the results section; interpretation in *Analysis*; untested fixes in *Ideas*; new checks in *Open items*.

### design/audio.md
- **Kind:** design for sound synthesis and output.
- **Holds:** signal path; instrument voice slots; note and instrument model; where sounds are defined; power; open audio work.
- **New notes:** a new slot in the slot table; a new instrument in its section; a new sound in *Where the sounds are defined*.

### design/lines-timeline.md
- **Kind:** design for lines (tug-of-war, forge-a-path) and the event timeline.
- **Holds:** build stages; the time base; line rules; forming lines without the page; the page; the timeline log.
- **New notes:** time rules in *Time*; line rules in *Lines*; forming in its section; page controls in *Page*; logged events in *Timeline*.

### design/mechanics.md
- **Kind:** ideas, not decisions: game mechanics mapped to what nodes can sense, judge and show.
- **Holds:** principles (sliding scale, degrading gracefully, no wrong blocks); judges; inputs and outputs; the built mechanics and what the map adds; the whistle; the likely first mechanics; further ones; measuring; setting them up.
- **New notes:** a mechanic in *The likely first mechanics* or the *Further mechanics* table; a rule of thumb in *Principles*. A mechanic once built goes in `design/user-guide.md`, with its design in its own file.

### design/event-sync.md
- **Kind:** design for how the network moves state: all of it as events (no latest-wins streams), built 2026-12-05.
- **Holds:** why; what's agreed; what each stream became; passing events on; holds; lines; admin actions; the page; order of work; as built (values and choices made while building, what's not done).
- **New notes:** decisions in *Agreed* or their topic's section; build details in *As built*.

### design/update.md
- **Kind:** design and reference for updating the firmware over Bluetooth.
- **Holds:** the steps; what happens when one fails; what's kept; the loader; its partitions, build and protocol.
- **New notes:** a failure case in *How it goes*; a byte layout in *Protocol*.

### design/wifi.md
- **Kind:** option study for reaching the network without a BLE browser.
- **Holds:** why it was set aside; constraints for any Wi-Fi option; radio sharing; the options; how to switch it on without a page; what it would touch.
- **New notes:** a new option in *The options*; phone or hotspot facts in *Constraints*; radio facts in *Radio sharing*.

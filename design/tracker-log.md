# Tracker scanning and sighting log: plan and format

What gets built: the scanning and logging part of the plan, some of which is described in `trackers.md`, but much of
which is implied by the parallel structures built for the related other parts of the design overall (the timeline:
`lines-timeline.md`, `event-sync.md`).
Phase 1 is the logger plus a check that it logged well, sufficient to be in place for the next game, to analyse
afterwards. Viewing, maps and realtime use come next, after that's done well enough to confirm it's working and logs
the relevant information (*Later*, below), and the format mustn't get in their way.
To test this is working in a useful way might need much of the mapping built.

**Required goal (the plan is wrong if it can't reach this):** locate trackers on a map, able to place one in any
reasonable location between or around any group of 3 buttons, if RSSI were a perfect measure of distance. Real-world
testing decides how accurate or useful it is; game rules allow for RSSI not being a great measure of distance. It
works alongside FTM; the RSSI numbers and collected data decide whether it works, so build for RSSI as distance.
- Each button's frames give, every frame, each node heard or not and its peak RSSI; with the scan fraction, not
  heard is information too. Frames line up across buttons by the network offset in each sector header.
- After the game, logs from several buttons are joined by address (in JS).
- **Realtime:** the same stream, lightly modified or prefixed (with the origin button), sent over the mesh. It's
  tightly packed so it can be distributed in realtime. The realtime form shares the same indices, node list and set
  where it can: in effect all buttons share a big common node list (so about 1024 nodes), and each button's own
  log re-lists only the nodes it has heard itself, since its log holds only its own sightings (they do gossip about
  each other's sightings). How indices are shared across buttons isn't settled yet.

## Scanning

- **The tracker scan:** a passive 1M scan (legacy and extended adverts on the 1M primary channels), interval 100 ms,
  window 90 ms, no duplicate filtering (other than hearing the same one multiple times within a frame time), until
  cancelled. Every advertiser heard is logged (no filtering yet).
- **When:** while logging is on: the button switched on, or in auto-off, with the radio up. Switched off: no scan,
  no log. Don't interfere with the low power modes (dead or overdischarge) or the ability to reach them.
- **Pauses:** because for now the network grows only by Coded connections from Coded adverts (planned to change
  later), the tracker scan stops whenever the host needs another discovery (e.g. the Coded scan for buttons) or
  initiates a connection, and restarts when that ends. Nothing assumes Coded means mesh or 1M means trackers (legacy
  adverts may later grow the network too: later planned to use legacy for mesh connections, then renegotiate).
  NimBLE's connect-while-scanning option isn't used. The scan fraction records the time lost.
- **Not logged:** adverts with no address (anonymous extended adverts: address type 0xFF, nothing to key them on).

## Nodes in RAM

- **The node table**, keyed by 7 bytes: address (6 bytes) and address type (public or random, from the advert's TxAdd
  bit as the controller reports it; resolved types 2 and 3 count as 0 and 1). For a random address, the top 2 bits
  of the address say whether it rotates: `11` static (fixed), `01` resolvable private and `00` non-resolvable
  (rotating).
- **Per node:** (address as key), index, address type, a rotating flag, advert properties, company id and name (if
  collected), last heard (local ms), the sector it was last defined in. About 24 bytes.
- **The set** (separate from the table): an ordered array of references to table entries, in bitfield order, with
  each slot's sighting for the current frame. Unheard time is from last heard.
- **The add queue** (separate): nodes waiting to be added, each with its pending sighting.
- **Size:** 1024 nodes (might tweak later). About 100 devices are on the field, and rotating addresses add more.
- **Indices:** u16. 0-255 for enrolled nodes (later: agreed across all buttons, never pruned, never defined in the
  log; their list is served separately). 256-65534 for the rest: each new node gets one more than the highest yet
  issued, so a node seen regularly keeps its index until it's pruned; seen again after that, it gets a new index (the
  decoder deduplicates by address). 0xFFFF is never issued (it's what erased flash reads as). When 65534 is reached,
  everything in the node table is renumbered from 256 up, the rest is dropped, and the next sector is flagged
  (indices renumbered: no definitions before it apply).
- **Pruning** (nodes not in the set), by last heard: fixed addresses after 15 min, rotating ones after 5 min (might
  bump these up: a pruned node that comes back costs a repeated definition and a new index; a tracker may move away
  and come back). Full, the longest unheard node not in the set goes first.

## Logging

- **Frames:** one per frame time (1 s) of local time, every frame of a run, closed on the local clock. A run starts
  when logging turns on (or at power-on with it on, if scanning is enabled) and ends when it turns off, at a reboot,
  when scanning is turned off, on dropping to dead battery, etc.
- **The set:** the nodes heard recently enough that they're worth putting in the bitfield every frame. A node leaves
  it after 10 s unheard (by time, decided by the firmware).
- **Adds:** at most 16 entries per frame. A node that can't be added this frame queues for the next, keeping the
  best RSSI of the frames it queued through, and marked more than once if heard in more than one.
- **Definitions:** a node is defined (address and the rest) in its add entry when its last definition is older than
  the lookback window (N sectors) or it has none. A node that stays in the set across N sectors is defined again
  (a refresh entry) in the first frames of the sector where its definition would fall out of the window, or in that
  sector's header if the first frame would need more than 16 (below). So every index used in sector `s` is defined
  in sectors `s-N` to `s`, or is enrolled.
- **Writing:** forward only. As a frame closes, its whole bytes are written; the last 0-7 bits wait in RAM for the
  next frame, and are padded with ones and written when the sector or the run ends. After each scan fraction the
  stream is padded with ones to a byte boundary, so each scan fraction is a point where everything before it is on
  flash. Each byte is written once; a reboot loses at most the last 0-7 bits (of the run's last frame).
- **Whole frames per sector:** a frame (with a scan fraction due after it) that doesn't fit in the sector's remaining
  bits goes in the next sector, which is opened with the set as it was at that frame's start.
- **Network time:** frames run on local time only. Each sector header records the network time offset as it stood
  at its start; a reader places frames by linear interpolation between sector starts (or exactly, via the timeline's
  jump events). Network time never cuts a sector, with one exception: when the offset has moved more than 5 min
  since the sector started (usually a lone button joining a network), the next frame starts a new sector, flagged.
- **Flash:** the `trackers` partition (data, subtype 0x42, 1.5 MB for debugging; the target is about 512 KB for 6 h),
  a ring of 4096-byte sectors; the oldest is erased when the newest fills. Sequence `q` (from 1) is in sector
  `(q - 1) % n`; at start-up the firmware finds the newest sector and continues after it with a new run in a fresh
  sector.
- **Data rate:** a frame is set size + 1 + 8 × heard bits, plus adds. 512 KB in 6 h is 194 bits/s: at 1 s frames,
  roughly 15-20 heard a frame with a set of about 40.

## Format (version 2)

Byte fields little-endian; bitstream fields MSB first, packed with no alignment (except after a scan fraction).

### Sector header (bytes, written when the sector is opened)

| Type | Field |
|---|---|
| u32 | sector sequence (for finding the log's newest sector by scanning) |
| u16 | `scanfrac_offset`: frames before the first scan fraction in the sector (keeps them evenly spaced across sectors: if every 256, and the last sector ended 200 frames after its last scan fraction, this is 56) |
| u32 | local ms (uptime, low 32 bits) at the start of the sector's first frame |
| i64 | network time offset, ms, at that moment: `s_net_off` (network time is `esp_timer` ms + `s_net_off`; `src/mesh.c`) |
| i8 | frame rate: 1 or -1, one a second; +5, five a second; -5, one every 5 s; 120, one every 2 min (0 never) |
| u8 | bits 0-3: scan fraction period `p` (one every 2^p frames; 15: none); bit 4: a run starts here (not continuous with the previous sector: there may have been a reboot, or just tracking off for a while); bit 5: started because the network offset moved over 5 min (the previous sector ended early); bit 6: definitions carry a company id; bit 7: definitions carry a name |
| u8 | bit 0: indices renumbered here (no definition before this sector applies); bits 1-7: 0 |
| u8 | lookback N, sectors (16) |
| u16 | nodes in the set at the first frame's start, i.e. the bitfield size |
| u16 × count | the indices of those nodes, in set (bitfield) order |
| u16 | re-listed nodes: count (usually 0) |
| definition × count | each as `u16 index, definition` (below; bit-packed, then padded with ones to a byte). Only nodes in the set whose last definition is now outside the window, when re-listing them would need more than 16 in the first frame; otherwise they're refresh entries in the frames |
| bitstream | frames |

### Frame (bitstream)

1. **Heard bits:** one per node in the set, in set order: **0 heard, 1 not heard**.
2. **Adding bit:** **0 entries follow, 1 none**.
3. **If entries follow:** 4 bits, count − 1 (1-16), then each entry:
   - 16 bits, index (0xFFFF never);
   - 1 bit: 1 a definition follows, 0 not;
   - the definition, if one follows (below);
   - if the index isn't in the set: its sighting byte. It joins the end of the set from the next frame. If it is in
     the set already, the entry is only a refresh of its definition: no sighting byte, the set unchanged.
4. **Sighting bytes:** one for each node whose heard bit was 0, in set order.
5. **Scan fraction**, after frame `scanfrac_offset` of the sector and every 2^p frames after it: 7 bits, 0-100, the %
   share of the time since the previous one (or the run's start) that the tracker scan was listening (running ×
   window / interval), then ones to the next byte boundary. 127 is never written, so a written fraction is distinct
   from erased flash (as any sighting or new node is: they have a 0 in the heard or adding bits).

**Sighting byte:** bit 7, heard more than once in the frame; bits 0-6, the peak RSSI as −dBm, 1-126 (127 reserved;
126 if the RSSI was -127 dBm). **0: the node leaves the set** after this frame.

### Definition (bitstream), 53 bits without the optional fields

| Bits | Field |
|---|---|
| 48 | address, as on air (least significant byte first); all ones never |
| 1 | address type: 0 public, 1 random |
| 4 | advert properties of the first advert heard: connectable, scannable, directed, legacy (MSB first) |
| 0, or 16 if header bit 6 | company id of the first manufacturer-specific data (0xFFFF none) |
| 0, or 4 + 8 × len if header bit 7 | name length 0-8, then the name (from the advert itself: the scan is passive, so no scan responses) |

### Reading

- **Where to start:** 64 KB (N sectors) before the part to be understood. A sector's header gives the set; the
  definitions of its indices are in the N sectors before it (back to its run's start, or the last renumbering, at
  most), or re-listed in its header.
- **A sector's frames end** where the next sector's header says, within the same run: (its local ms − this one's) /
  frame time frames. The run's last sector ends where its bytes do: its erased tail reads as frames with nothing heard
  and nothing added, and no scan fraction (127), so it never changes the set. The next run's first network time
  bounds it.
- **A reboot's cut:** the last 0-7 bits written read as ones. Mostly that hits a reserved value (index 0xFFFF, an
  all-ones address, a sighting of 127, a scan fraction of 127) or reads as not heard; but the end of a sighting byte
  or scan fraction can read as a plausible wrong value, and a cut removal as a sighting. So a reader drops the last
  written frame of each run.
- **A reader must not fail** on a reserved value, an index with no definition, or reading past a sector's end: it
  stops that sector and reports it.

## Reading it out, and the check

- **Readout:** characteristic 11 (`5c0b000b-…`), over a direct link. Notifications are `[u32 sequence, u16 byte
  offset, data]`, every sector from the requested sequence to the newest (the open one up to what's written), then
  `[u32 0xFFFFFFFF]` on catching up to the end.
  - Write `[1, u32 from sequence]`: download, then the end marker, then stop.
  - Write `[2, u32 from sequence]`: the same, then keep streaming as it's written (the start of the realtime form;
    a sync process happens on the realtime version of sending the sightings stream) until `[0]`.
  - Write `[0]` to stop.
  - From sequence 0: op 1, the oldest there is; op 2, the newest minus N (the lookback window, so the definitions
    are there). One readout per link at a time; a new request replaces it.
  - Saved by the page as a file: the sectors in sequence order, 4096 bytes each (what wasn't sent, as erased: 0xFF).
- **The check (page):** a "Tracker log" button with the wake log and radio stats: it reads the log, saves it as a
  file, decodes it (in JS, the decoder the later views will use) and shows a text summary in the same place: sectors
  and runs, time covered, frames, nodes defined (fixed and rotating), the set's size, how many heard per frame, adds
  per frame, scan fractions, the most-heard nodes, and any read errors. An "open file" for a saved log.
- **Realtime visualiser (page):** RSSI live, from the directly connected buttons streaming their logs (op 2), decoded
  by the same JS decoder as they arrive. Ideally a map; a graph over time first, since it's simpler (a map needs the
  buttons' positions): one chart per tracker, a line per button hearing it, with gaps where it isn't heard. Nothing
  else on the page.
- **Format tests:** a Python decoder written from this spec (`tools/tracker_log.py`, which also writes every
  sighting as CSV), checking logs from the firmware: the structure, and
  cases covering more than 16 new in a frame, dropout and re-adding within and beyond the window, a refresh at the
  window's edge, re-listing in a header, a full sector, a run cut by a reboot, the ring wrapping.

## Later (not phase 1)

- Viewing several buttons' logs together, distances, a map (with FTM and the page's GPS), heat maps, and the
  realtime visualiser as a map. RSSI against distance per address, once the buttons have positions.
- Realtime RSSI from buttons reached through the mesh, not only directly connected ones.
- Realtime: game rules decided in the buttons' firmware from what they hear, sent over the network as sightings,
  e.g. prevent capture if a point is contested by nearby enemies; destroy the gate when the bomb reaches it, etc.
- Enrolment (indices 0-255 agreed *persistently* and reliably across buttons) and filtering to enrolled nodes.
- TODO: should phase 1 include sending the streams and syncing them? or phase 1.5? (nothing is useful to use until
  there's a map; but logging a game in shadow mode to analyse would make more sense if we're analysing logs that look
  like what logs would look like, i.e. with semi-correlated node indexes between buttons)

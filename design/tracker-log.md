# Tracker scanning and sighting log: plan and format

What gets built: the scanning and logging part of the plan, sdome of which is described in `trackers.md`, but much of which is implied by the paralell structures built for the related other parts of the design overall.
Phase 1 is the logger plus a check that it logged well, sufficient to be in place for the next game, to analyse afterwards.
viewing, maps and realtime use come next after thats done well enough to confirm its working and logs the relevant information (phrased as *Later*, below) and the format mustn't get in their way.
To test this is working in a useful way, might need much of the mapping built.

## Scanning

- **The tracker scan:** a passive 1M scan (legacy and extended adverts on the 1M primary channels), interval 100 ms,
  window 90 ms, no duplicate filtering (other than hearing the same one multiple times within a frame time), until cancelled. Every advertiser heard is logged (no filtering yet).
- **When:** while logging is on: the button switched on, or in auto-off, with the radio up. Switched off: no scan,
  no log. Dont interfere with the low power modes - dead or overdischarge - or the ability to reach those.
- **Pauses:** because currently (although planned to change later), networth grows only by coded connections from coded advert, the tracker scan stops whenever the host needs another discovery (e.g. the Coded scan for buttons) or
  initiates a connection, and restarts when that ends. Nothing assumes Coded means mesh or 1M means trackers (legacy
  adverts may later grow the network too - later planned to use legacy for mesh connections, then renegotiate). NimBLE's connect-while-scanning option isn't used. The scan fraction records the time lost.
- **Not logged:** adverts with no address (anonymous extended adverts).

## Nodes in RAM

- **Key:** 7 bytes: address (6 bytes) and address type (public or random, from the advert's TxAdd bit as the controller
  reports it; resolved types 2 and 3 count as 0 and 1). For a random address, the top 2 bits of the address say
  whether it rotates: `11` static (fixed), `01` resolvable private and `00` non-resolvable (rotating).
- **Per node:** (address as key), index, type, advert properties, company id and name (if collected), last heard (local ms),
  sector of its last definition, in the set or not, its unheard time, a pending sighting (below).
- **Indices:** u16. 0-255 for enrolled nodes (later: agreed across all buttons, never pruned, never defined in the
  log; their list is served separately). 256-65535 for the rest: each new node gets one more than the highest yet
  issued in this run, so a node seen regularly keeps its index until it's pruned; seen again after that, it gets a
  new index (the decoder deduplicates by address). Numbering restarts at 256 each run.
- **Pruning** (nodes not in the set), by last heard: fixed addresses after 15 min, rotating ones after 5 min. The
  table holds 512 nodes (might tweak count later); full, the longest unheard node not in the set goes first.

## Logging

- **Frames:** one per `frame ms` (1000) of local time, every frame of a run, closed on the local clock. A run starts
  when logging turns on (or at power-on with it on, if scanning is enabled) and ends when it turns off or at a reboot or when scanning is turned off, or dropping to dead battery, etc
- **The set:** the nodes heard recently enough they are worth putting in the bitfield every frame. A node leaves it after 10 s unheard (by time, decided by the firmware).
- **Adds:** at most 16 entries per frame. A node that can't be added this frame queues for the next, keeping the
  best RSSI of the frames it queued through, and marked more than once if heard in more than one.
- **Definitions:** a node is defined (address and the rest) in its add entry when its last definition is older than
  the lookback window (N sectors) or it has none. A node that stays in the set across N sectors is defined again
  (a refresh entry) in the first frames of the sector where its definition would fall out of the window. So every
  index used in sector `s` is defined in sectors `s-N` to `s`, or is enrolled.
- **Writing:** forward only. As a frame closes, its whole bytes are written; the last 0-7 bits wait in RAM for the
  next frame, and are padded with ones and written when the sector or the run ends. Each byte is written once; a
  reboot loses at most those 0-7 bits (of the run's last frame).
- **Whole frames per sector:** a frame (with a scan fraction due after it) that doesn't fit in the sector's remaining
  bits goes in the next sector, which is opened with the set as it was at that frame's start.
- **Network time:** frames run on local time only. Each sector header records the network time offset as it stood
  at its start; a reader places frames by linear interpolation between sector starts (or exactly, via the timeline's
  jump events). Network time never cuts a sector, with one exception: when the offset has moved more than 5 min
  since the sector started (usually a lone button joining a network), the next frame starts a new sector, flagged.
- **Flash:** the `trackers` partition (data, subtype 0x42, 1.5 MB), a ring of 4096-byte sectors; the oldest is
  erased when the newest fills. Sequence `q` (from 1) is in sector `(q - 1) % n`; at start-up the firmware finds
  the newest sector and continues after it with a new run in a fresh sector.

## Format (version 2)

Byte fields little-endian; bitstream fields MSB first, packed with no alignment.

### Sector header (bytes, written when the sector is opened)

| Offset | Type | Field |
|...|---|---|
|...| u32 | sector sequence, since boot - for log tail end recovery by scanning |
|...| u16 | scanfrac_offset - index of the first scan frac within the sector (allows even spacing between sectors, e.g. if every 256, and last sector ended with 200 frames since scan frac, this would be at 56 in this sector) |
|...| u32 | local ms (uptime) at the start of the sector's first frame (32lsb) |
|...| i64 | network time offset, ms (network time − local ms), at that moment of the first frame of the sector being written (which writes the header) - (TODO: check if this is the same offset used elsewhere for network time sync - this shouldnt be a calc, this should be the tracking offset we already use for the network time calc) |
|...| i8 | frame rate , +/-1=1 per sec, +5=5/sec, -5=every 5 sec 120 = every 2 min |
|...| u8 | bits 0-3: scan fraction period `p` (one every 2^p frames; 15: none); bit 4: a run starts here (i.e. previous is non-consequcity with this - there may have been a reboot, or just tracking off for a while); bit 5: re-started because the network offset moved over 5 min - previous sector incomplete; bit 6: definitions carry a company id; bit 7: definitions carry a name |
|... | u8 | lookback N, sectors (16) |
| .. | u16 | nodes in the set at the first frame's start, i.e. bitfield size |
| ...| u16 × count | indexes of the node infos as they map to the set order in bitfield |
| ...| u16 | lost nodes count (only if first frame would require more than 16 new node infos)
| ...| sizeof(nodeinfo) × lostcount | only includes nodes not recoverable by scanning the previous N sectors - i.e. this is the list which were introduced N+1 sectors ago and are still recently sighted - so the first frame doesnt need to reintroduce more than 16 in one frame. same format as 'add node' within a frame, but u16 count |
|... | bitstream | frames |

### Frame (bitstream)

1. **Heard bits:** one per node in the set, in set order: **0 heard, 1 not heard**.
2. **Adding bit:** **0 entries follow, 1 none**.
3. **If entries follow:** 4 bits, count − 1 (1-16), then each entry:
   - 16 bits, index;
   - 1 bit: 1 a node info definition follows, 0 not;
   - the definition, if one follows (below);
   - if the index isn't in the set: its sighting byte. It joins the end of the set from the next frame. If it is in
     the set already, the entry is only a refresh of its definition: no sighting byte, the set unchanged.
4. **Sighting bytes:** one for each node whose heard bit was 0, in set order.
5. **Scan fraction**, after every frame  whose run frame number + 1 is scanfrac_offset over a multiple of 2^p: 7 bits, 0-100, the % share
   of the time since the previous one (or the run's start) that the tracker scan was listening (running × window /
   interval). 127 is never written, so this proves a written log, guarenteed distinct from 'no sighting' (any sighting or new nodes have a 0 in heard/adding, which is distinct from erased log. and overall, 0xFF bytes at truncated log should not corrupt state and should read as no sightings)

**Sighting byte:** bit 7, heard more than once in the frame; bits 0-6, the peak RSSI as −dBm, 1-126 (127 reserved, use 126 if rssi=-127dbm). **0: the
node leaves the set** after this frame.

### Definition (bitstream), 53 bits without the optional fields

| Bits | Field |
|---|---|
| 48 | address, as on air (least significant byte first) |
| 1 | address type: 0 public, 1 random |
| 4 | advert properties of the first advert heard: connectable, scannable, directed, legacy (MSB first) |
| 0 or 16 if header bit 6| company id of the first manufacturer-specific data (0xFFFF none) |
| 0 or 4 + 8 × len if header bit 7 | name length 0-8, then the name (from the advert itself: the scan is passive, so no scan responses) |

### Reading

- **A sector's frames end** where the next sector's frame number says (same run). The run's last sector ends where
  its bytes do: its erased tail reads as frames with nothing heard and nothing added, and a scan fraction of 127
  (not written), so it never changes the set. The next run's first network time bounds it.
- **Starting anywhere:** a sector's header gives the set; the definitions of its indices are in the N sectors before
  it (back to its run's start at most). but it also allows re-listing things from N+1 ago that would now be outside the lookback, but wouldnt fit in the normal 16 additions per frame. these will only be present if the first frame actually would require adding more than 16 new nodes. usually 0, and normal add-node are use, if any
- **A reader must not fail** on a reserved value, an index with no definition, or reading past a sector's end: it
  stops that sector and reports it.

## Reading it out, and the check

- **Readout:** characteristic 11 (`5c0b000b-…`), over a direct link. Write `[1, u32 from sequence]`: the button
  notifies every sector from there to the newest (the open one up to what's written), each notification
  `[u32 sequence, u16 byte offset, data]`, then `[u32 0xFFFFFFFF]` at first catchup to the end, then continue to stream
  . Write `[0]` to stop. TODO: shopuld this auto-stream, or write 2 to stream, and 1 to download, then 0xffffffff and then stop?
- **The check (page):** a "Tracker log" button with the wake log and radio stats: it reads the log, saves it as a
  file, decodes it (in JS, the decoder the later views will use) and shows a text summary in the same place: sectors
  and runs, time covered, frames found versus frame numbers, nodes defined (fixed and rotating), the set's size, how
  many heard per frame, adds per frame, scan fractions, the most-heard nodes, and any read errors. An "open file"
  for a saved log. Nothing else on the page.
- **Format tests:** the firmware's own `track.c` built for the host, fed scripted adverts covering: more than 16 new
  in a frame, dropout and re-adding within and beyond the window, a refresh at the window's edge, a full sector, a
  run cut by a reboot, the ring wrapping. Its log is decoded by the page's decoder and checked against what the
  script did.
- a sync process happens on the realtime version of sending the sightings stream, otherwise streamed until write 0.

## Later (not phase 1)

- Viewing several buttons' logs together, distances, a map (with FTM and the page's GPS), heat maps.
- Realtime: game rules decided on the buttons firmware from what they hear, sent over the network as sightings, e.g. prevent capture if point is contested by nearby enemies; destory the gate when the bomb reaches it, etc.
- Enrolment (indices 0-255 agreed *persistently* and reliably across buttons) and filtering to enrolled nodes.
- TODO: should phase 1 include sending the streams and syncing them? or phase 1.5? (nothing is useful to use until theres a map; but logging a game in shadow mode to analyse would make more sense if we're analysing logs that look like what logs would look like, i.e. with semi-correlated node indexes between buttons)


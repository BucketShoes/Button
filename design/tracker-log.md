# Tracker scanning and sighting log: plan and format

What gets built for pieces 4 and 5 of `trackers.md` (scanning and logging), for the next game. Phase 1 is the
logger plus a check that it logged well; viewing, maps and realtime use come later (*Later*, below) and the format
mustn't get in their way.

## Scanning

- **The tracker scan:** a passive 1M scan (legacy and extended adverts on the 1M primary channels), interval 100 ms,
  window 90 ms, no duplicate filtering, until cancelled. Every advertiser heard is logged (no filtering yet).
- **When:** while logging is on: the button switched on, or in auto-off, with the radio up. Switched off: no scan,
  no log.
- **Pauses:** the tracker scan stops whenever the host needs another discovery (e.g. the Coded scan for buttons) or
  initiates a connection, and restarts when that ends. Nothing assumes Coded means mesh or 1M means trackers (legacy
  adverts may later grow the network too). NimBLE's connect-while-scanning option isn't used. The scan fraction
  records the time lost.
- **Not logged:** adverts with no address (anonymous extended adverts).

## Nodes in RAM

- **Key:** address (6 bytes) and address type (public or random, from the advert's TxAdd bit as the controller
  reports it; resolved types 2 and 3 count as 0 and 1). For a random address, the top 2 bits of the address say
  whether it rotates: `11` static (fixed), `01` resolvable private and `00` non-resolvable (rotating).
- **Per node:** index, address, type, advert properties, company id and name (if collected), last heard (local ms),
  sector of its last definition, in the set or not, its unheard time, a pending sighting (below).
- **Indices:** u16. 0-255 for enrolled nodes (later: agreed across all buttons, never pruned, never defined in the
  log; their list is served separately). 256-65535 for the rest: each new node gets one more than the highest yet
  issued in this run, so a node seen regularly keeps its index until it's pruned; seen again after that, it gets a
  new index (the decoder deduplicates by address). Numbering restarts at 256 each run.
- **Pruning** (nodes not in the set), by last heard: fixed addresses after 15 min, rotating ones after 5 min. The
  table holds 384 nodes; full, the longest unheard node not in the set goes first.

## Logging

- **Frames:** one per `frame ms` (1000) of local time, every frame of a run, closed on the local clock. A run starts
  when logging turns on (or at power-on with it on) and ends when it turns off or at a reboot.
- **The set:** the nodes heard recently. A node leaves it after 10 s unheard (by time, decided by the firmware).
- **Adds:** at most 16 entries per frame. A node that can't be added this frame waits for the next, keeping the
  best RSSI of the frames it waited through, and marked more than once if heard in more than one.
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
|---|---|---|
| 0 | 3 bytes | magic `"TRK"` |
| 3 | u8 | format version (2) |
| 4 | u32 | sequence |
| 8 | u32 | frame number within the run of the sector's first frame (0 at the run's start) |
| 12 | u32 | local ms (uptime) at the start of the sector's first frame |
| 16 | i64 | network time offset, ms (network time − local ms), at that moment |
| 24 | u16 | frame ms |
| 26 | u8 | bits 0-3: scan fraction period `p` (one every 2^p frames; 15: none); bit 4: a run starts here; bit 5: started because the network offset moved over 5 min; bit 6: definitions carry a company id; bit 7: definitions carry a name |
| 27 | u8 | lookback N, sectors (16) |
| 28 | u16 | nodes in the set at the first frame's start |
| 30 | u16 × count | their indices, in set order |
| 30 + 2 × count | bitstream | frames |

### Frame (bitstream)

1. **Heard bits:** one per node in the set, in set order: **0 heard, 1 not heard**.
2. **Adding bit:** **0 entries follow, 1 none**.
3. **If entries follow:** 4 bits, count − 1 (1-16), then each entry:
   - 16 bits, index;
   - 1 bit: 1 a definition follows, 0 not;
   - the definition, if one follows (below);
   - if the index isn't in the set: its sighting byte. It joins the end of the set from the next frame. If it is in
     the set already, the entry is only a refresh of its definition: no sighting byte, the set unchanged.
4. **Sighting bytes:** one for each node whose heard bit was 0, in set order.
5. **Scan fraction**, after every frame whose run frame number + 1 is a multiple of 2^p: 7 bits, 0-100, the share
   of the time since the previous one (or the run's start) that the tracker scan was listening (running × window /
   interval). 127 is never written.

**Sighting byte:** bit 7, heard more than once; bits 0-6, the peak RSSI as −dBm, 1-126 (127 reserved). **0: the
node leaves the set** after this frame.

### Definition (bitstream), 53 bits without the optional fields

| Bits | Field |
|---|---|
| 48 | address, as on air (least significant byte first) |
| 1 | address type: 0 public, 1 random |
| 4 | advert properties of the first advert heard: connectable, scannable, directed, legacy (MSB first) |
| 16 | if header bit 6: company id of the first manufacturer-specific data (0xFFFF none) |
| 4 + 8 × len | if header bit 7: name length 0-8, then the name (from the advert itself: the scan is passive, so no scan responses) |

### Reading

- **A sector's frames end** where the next sector's frame number says (same run). The run's last sector ends where
  its bytes do: its erased tail reads as frames with nothing heard and nothing added, and a scan fraction of 127
  (not written), so it never changes the set. The next run's first network time bounds it.
- **Starting anywhere:** a sector's header gives the set; the definitions of its indices are in the N sectors before
  it (back to its run's start at most).
- **A reader must not fail** on a reserved value, an index with no definition, or reading past a sector's end: it
  stops that sector and reports it.

## Reading it out, and the check

- **Readout:** characteristic 11 (`5c0b000b-…`), over a direct link. Write `[1, u32 from sequence]`: the button
  notifies every sector from there to the newest (the open one up to what's written), each notification
  `[u32 sequence, u16 byte offset, data]`, then `[u32 0xFFFFFFFF]`. Write `[0]` to stop.
- **The check (page):** a "Tracker log" button with the wake log and radio stats: it reads the log, saves it as a
  file, decodes it (in JS, the decoder the later views will use) and shows a text summary in the same place: sectors
  and runs, time covered, frames found versus frame numbers, nodes defined (fixed and rotating), the set's size, how
  many heard per frame, adds per frame, scan fractions, the most-heard nodes, and any read errors. An "open file"
  for a saved log. Nothing else on the page.
- **Format tests:** the firmware's own `track.c` built for the host, fed scripted adverts covering: more than 16 new
  in a frame, dropout and re-adding within and beyond the window, a refresh at the window's edge, a full sector, a
  run cut by a reboot, the ring wrapping. Its log is decoded by the page's decoder and checked against what the
  script did.

## Later (not phase 1)

- Viewing several buttons' logs together, distances, a map (with FTM and the page's GPS), heat maps.
- Realtime: game rules decided on the buttons from what they hear, sent over the network as events.
- Enrolment (indices 0-255 agreed across buttons) and filtering to enrolled nodes.
- Timing of one advert heard by several buttons (for sync).

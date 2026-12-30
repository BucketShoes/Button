# Logs: the scan log on each button, and the page's recording

First build, 2026-12-09, for real records of a game to tune from afterwards. A debug log, kept fairly raw; a
smaller playback log (for GMs: scoring, replays) can come later, from what these show matters.

## The scan log (src/slog.c, on each button)

- **Where:** its own flash partition (2MB on button nodes and other 8MB+ flash nodes), `scanlog` (0x410000; the audio partition went from 4 MB to 1 MB to make
  room: the ADPCM clip is about 660 KB at the same offset, so it doesn't need uploading again). A ring of 4 KB
  sectors, each erased just before it's used, starting with a header (`SLG1`, a sequence number, the epoch, the
  node id, a version), then records: `u8 type, u8 length, payload`. An erased byte where a type would be is the end
  of a sector's records. After a start, writing carries on in a new sector.
- **What, per button (its own data only):**
  - **Scan-log version 3** (from 2026-12-24; the header's version byte): the header is 24 bytes, ending with the
    i64 network ms of the sector's start (-1: not known then). Records are timed by the radio schedule: a SYNC says
    where the next SPAN starts and what the schedule is, and every SPAN after it is the schedule's next span, so
    times take no bytes of their own.
  - **SYNC** (6, version 3): u32 network ms, low 32 bits, of the next SPAN's start (its high bits: those that put
    it nearest the header's time), then the schedule: u8 flags (bits 0-1 the mesh scan's phase, bit 2 both ways,
    bit 3 a schedule with this node in it), u16 the period (ms), u8 tracker periods per window, u8 slots per cycle, u8
    nodes, u16 a sum of the node list (12 bytes). Each sector's first SPAN has one before it, and so does any SPAN
    that isn't the schedule's next span after the one before it (skipped spans, a start, the schedule or the clock
    changing). With no schedule (bit 3 clear) spans are periods from each 2^24 ms epoch's start.
  - **TIME** (1; versions 1 and 2): i64 network ms, u32 uptime ms, and in version 2 u16 ms: the length of each SPAN
    record after it (12 bytes: 1000 ms). One started each sector, and one went in wherever a span didn't start
    where the last one ended or was of another length.
  - **SPAN** (2; called SEC until 2026-12-23, when spans were always 1000 ms), each span while the button is on or
    in auto-off. From version 3 a span is one of the radio schedule's (`design/map.md`, "Radio schedule"): a period
    of the tracker scan, or the inserted mesh scan as one; windows are gaps (the tracker scan is held in them), so
    spans aren't evenly spaced. The first after starting is part of one. (Version 2: the device scan's spans, a
    window or a Coded slot as one.) How much of that span the scanner was listening
    (0–100 %: the Coded scan, connects and FTM pause it; so "not heard" can be told from "not listening"), a bitmap
    of the slots heard, and a byte per slot heard: the loudest RSSI as a 6-bit bin (2 dB from −10 to −49, 1 dB from
    −50 to −86, 2 dB from −87 to −100, clamped at the ends) and a 2-bit count of adverts (1, 2, 3–4, 5 or more: 5
    or more is faster than 200 ms on average, so a fast advertiser shows as that, not as more data).
  - **SLOT** (3): a slot's device: the address and its type, the kind, the manufacturer's company id, up to 8
    characters of name, and (from 2026-12-09) its advert interval as the button estimates it. Written when the slot is taken, when its kind or name is learnt, and again every 10 minutes
    while it's heard (so a reader starting part-way round the ring still learns it).
  - **FTM** (4), each session it starts: the peer, IDF's status (or "no result in its turn"), the distance, the round
    trip raw and estimated, the frames reported and how many were valid, their average RSSI, the spread, and how
    long it took from asking. Then the responder's channel; until version 3 a u32, the window's slot number (version 1)
    or zero in 100 ms (version 2). From version 3 (17 bytes) its time is the window's: the one after the last SPAN
    before it.
  - **LINKS** (5), every minute: each button link's peer, RSSI and PHY. (Battery, settings and the network's events
    are in the timeline already.)
- **Size:** at 1 s spans, about 75 B/s with ~100 devices about and ~60 heard in each: 2 MB is about 7 hours; with 80
  devices in range, well over 4. Longer spans write less (a device is put down once a span).
- **Writes:** gathered in RAM and written every 5 s or 256 bytes (a reset loses that much at most), and before deep
  sleep and a reboot. Nothing is written at dead or in overdischarge (what's buffered is dropped). A sector is
  erased about once a minute; each is reused every several hours.
- **Erase** (command 25): a new epoch (kept in NVS); the old sectors are no longer downloaded, and are overwritten
  as the ring goes round (erasing 2 MB at once would stall the button for about 20 s).
- **Download:** over a direct link only (it isn't passed through the network): the page asks for the info, then
  each sector of the current epoch in order (frames 13 and 14, `design/ble-protocol.md`). Saved as a `.bin` file:
  `SLOGFILE`, u16 node, f64 the page's wall-clock ms at the download, u32 the network ms then (so times can be
  turned into local times), then each sector as u16 length and its bytes.
- **CSV:** the page's Logs section (inside Map) turns such a file into two CSV files: readings (a row per device per second:
  local time, network ms, the span's length, slot, address, kind, company, name, the RSSI bin's range, the advert
  count, listening %)
  and the rest (times, slots, FTM sessions, links).

## The page's recording (docs/slog.js)

Every frame the page receives, from any link, with the wall-clock time and the link's button, kept in IndexedDB
until cleared (on by default; Logs section). "Save recording" makes one file, of the last few hours or all of it, gzipped: `PAGEREC1`, then per frame f64 ms,
u16 node, u16 length, the frame. It covers only what reaches the page while it's connected, but includes the
timeline as it arrived. At the end, as JSON in frames of
type 255: the timeline's events of that time, the nodes' latest settings and places, the browser's map settings, and the
notes. The phone's own readings are always recorded once the location is allowed, and left out of the file unless "with my
position" is ticked: JSON in frames of type 254, each location fix (`k: "gps"`: x and y in metres from the map's origin,
accuracy, altitude and its accuracy, course, speed, and `o`, when that origin was set) and the way it faces when that
changes (`k: "face"`: degrees from north, tilt beta and gamma). None while the origin isn't set, or over 4 km off. (For a
few hours on 2026-12-30 they were 16 bytes instead: `docs/slog.js`, `note`.)

## Later

- Download over 2M, or USB.
- A playback log, smaller, from what the debug logs show matters.
- The reports' freshness rebuild (`design/trackers.md`) may change what's worth logging.

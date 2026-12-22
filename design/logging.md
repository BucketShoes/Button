# Logs: the scan log on each button, and the page's recording

First build, 2026-12-09, for real records of a game to tune from afterwards. A debug log, kept fairly raw; a
smaller playback log (for GMs: scoring, replays) can come later, from what these show matters.

## The scan log (src/slog.c, on each button)

- **Where:** its own 2 MB flash partition, `scanlog` (0x410000; the audio partition went from 4 MB to 1 MB to make
  room: the ADPCM clip is about 660 KB at the same offset, so it doesn't need uploading again). A ring of 4 KB
  sectors, each erased just before it's used, starting with a header (`SLG1`, a sequence number, the epoch, the
  node id, a version), then records: `u8 type, u8 length, payload`. An erased byte where a type would be is the end
  of a sector's records. After a start, writing carries on in a new sector.
- **What, per button (its own data only):**
  - **TIME** (1): i64 network ms, u32 uptime ms, and from 2026-12-23 u16 ms: the length of each SPAN record after it
    (12 bytes, before then: 1000 ms). Each sector starts with one, and one goes in wherever a span doesn't start
    where the last one ended (a gap, a ranging window, the network clock moving) or is of another length.
  - **SPAN** (2; called SEC until 2026-12-23, when spans were always 1000 ms), each span while the button is on or
    in auto-off. Spans follow the radio schedule (`design/map.md`, "Radio schedule"): each of the device scan's
    spans between ranging windows (its setting, e.g. 3.55 s), a window, or a Coded scan slot, so they aren't whole
    seconds or evenly spaced; with no schedule, the setting's span on network time. How much of that span the scanner was listening
    (0–100 %: the Coded scan, connects and FTM pause it; so "not heard" can be told from "not listening"), a bitmap
    of the slots heard, and a byte per slot heard: the loudest RSSI as a 6-bit bin (2 dB from −10 to −49, 1 dB from
    −50 to −86, 2 dB from −87 to −100, clamped at the ends) and a 2-bit count of adverts (1, 2, 3–4, 5 or more: 5
    or more is faster than 200 ms on average, so a fast advertiser shows as that, not as more data).
  - **SLOT** (3): a slot's device: the address and its type, the kind, the manufacturer's company id, up to 8
    characters of name, and (from 2026-12-09) its advert interval as the button estimates it. Written when the slot is taken, when its kind or name is learnt, and again every 10 minutes
    while it's heard (so a reader starting part-way round the ring still learns it).
  - **FTM** (4), each session it starts: the peer, IDF's status (or "no result in its turn"), the distance, the round
    trip raw and estimated, the frames reported and how many were valid, their average RSSI, the spread, and how
    long it took from asking.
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
- **CSV:** the page's Logs section turns such a file into two CSV files: readings (a row per device per second:
  local time, network ms, the span's length, slot, address, kind, company, name, the RSSI bin's range, the advert
  count, listening %)
  and the rest (times, slots, FTM sessions, links).

## The page's recording (docs/slog.js)

Every frame the page receives, from any link, with the wall-clock time and the link's button, kept in IndexedDB
until cleared (on by default; Logs section). "Save recording" makes one file: `PAGEREC1`, then per frame f64 ms,
u16 node, u16 length, the frame. It covers only what reaches the page while it's connected, but includes the
timeline as it arrived.

## Later

- Download over 2M, or USB.
- A playback log, smaller, from what the debug logs show matters.
- The reports' freshness rebuild (`design/trackers.md`) may change what's worth logging.

# Locating devices: reports, model, filter, calibration and display (spec, 2026-12-09; not built)

Replaces the "freshness" note in `trackers.md` and the device placement in `map.md` ("Devices"). The parts below
work together; the order to build them in is at the end.

## What it's for

- **Zones more than coordinates:** near an objective, in a base, at the setup area. There are more nodes listening
  than there are zones, so several observers should give tighter bounds than any one.
- **Mechanics can carry a lot of it:** "stand close enough that the light turns on" (the nearest node's own reading,
  decided on that node) works without any of this. Placement is for the map and for zones spanning several nodes.
- **Honest display:** show what's heard and how sure the placement is, instead of a precise-looking dot.

## Why it's hard

A reading from a body-worn tag scatters about 4–8 dB (one standard deviation) from fading, the body and the
antennas' directions. With path loss `RSSI = P − 10·n·log10(d)` and n = 2.5, a 6 dB error is a factor of
10^(6/25) ≈ 1.7 in distance. An iTag advertises every 3.5 s, so there are few readings, each weak. The gains come
from using every reading well: adding them up over time, counting the ones that didn't come, and knowing which way
the errors go.

## 1. Reports (firmware: the freshness rebuild)

Each period (1 s), a button reports **every device it heard in that period**, not just changes:

- **Entry:** slot, the period's peak RSSI in 6 bits (the scan log's bins, −10 to −100 dBm) and the advert count in
  2 bits (1, 2, 3–4, 5+): 2 bytes, as now. No entry means not heard this period. "Gone" isn't sent: silence and
  the listening time say it.
- **Listening time:** each item says how much of its period the scanner was listening (0–100 %, as the scan log's
  coverage), so time spent on Coded scans, connect attempts and FTM doesn't count as misses.
- **Advert interval:** each button estimates each device's interval from the gaps between the adverts it hears (the
  shortest gap seen often, allowing for the 0–10 ms random delay the spec adds to each one), and sends it in the
  device's name record, rounded on a log scale. A device that changes rate (a phone) is re-estimated.
- **Expected adverts** in a period are listening time / interval. Hits and expected for each period carry nearly
  everything the order (hit, miss, hit) would, since misses are close to independent. Per-advert timing would only
  add which expected advert fell when the radio was busy, and listening time already covers that.
- **The peak, not a mean,** stays: bodies and fading only take signal away, so the loudest is the least wrong.
- **Size:** one entry per heard device per node per second. iTags: about one in three periods. Phones and buttons:
  every period. Before building, replay a game's scan logs to count the bytes these reports would have made per
  link, against what the Coded links carry; if too many, devices heard every period go to 2 s periods.

## 2. The model (page)

For a device at distance d from a node:

- **Expected RSSI:** `P_dev + G_node − 10·n·log10(d)`. P_dev is the device's 1 m level (§4), G_node the node's
  offset (0 unless §4 shows it helps), n the exponent (2.5 until the logs say otherwise).
- **The error is lopsided:** a reading can be far weaker than expected (a body, up to about 20 dB) but rarely much
  stronger. The likelihood is a Gaussian (σ about 5 dB) on the strong side and a long, flat tail on the weak side.
  So a strong reading pins a device close; a weak one says "at least this far, probably".
- **Hits:** the chance of hearing each expected advert falls with distance: about 0.9 near (collisions), falling to
  0 as the expected RSSI nears the receiver's limit (about −95 dBm). A period with k hits of m expected gives the
  binomial likelihood. A miss is weaker evidence than a hit, but many of them add up, and a node that should
  hear a device and doesn't is often the best clue there is.

## 3. The filter (page)

One per device that's shown (enrolled trackers first), in a worker:

- **A grid** of 2 m cells over the nodes' area plus a margin, holding how likely the device is to be in each.
- **Each second:** spread it by how far the device could have moved (players about 3 m/s; objects nearly 0; a class
  per tracker type), then multiply in every node's likelihood for that period (§2), and normalise.
- **Nodes' positions** come from the map. A mobile node's are uncertain, so its readings count for less.
- **Out:** the most likely point, the area holding 50 % and 90 % of the probability, and the chance of being in each
  zone (once zones exist).
- **Stale data fades by itself:** without new hits, the spread widens each second, and expected-but-missed adverts
  push the device away from the nodes that should hear it. No freshness time constants or easing to tune.
- **Cost:** 100 × 100 m at 2 m is 2,500 cells; × 80 devices × 12 nodes a second is about 2.4 M small updates a
  second, fine in a worker. Cells under a threshold are skipped.

## 4. Calibration

- **Trackers' levels (P_dev):**
  - Tags differ from each other by several dB, and each is a little directional.
  - **Sack calibration, before a game:** all the tags in a sack beside a node (or among a few), shaken about for a
    couple of minutes so their directions average out. Each tag's level is its mean RSSI less the mean over all
    of them, per node, averaged across nodes. The page runs it (start, a countdown, then the results to accept).
  - Kept as a tracker setting, with its name (it spreads newest-wins like names, `trackers.md`).
  - During a game a tag's level moves only very slowly (a moving average over hours, from how far its readings sit
    above or below what the filter expects). Phones and watches have no fixed level, so theirs is estimated in-game
    the same way, over minutes.
- **The field (n, and the 1 m level):**
  - Buttons hear each other's adverts every 100–150 ms, at known distances (FTM, or locked).
  - But the buttons' antennas are directional and mounted at all angles, and buttons are carried differently, so a
    pair's reading mostly measures how those two are turned.
  - So it's done offline first: from a game's logs, fit n and the 1 m level over all the pairs, and a per-node G;
    keep each only if replaying the game with it (§6) places things better than without. If it doesn't, the
    defaults stay.
- **What the defaults are:** set from the logs of the first games (−65 dBm at 1 m and n = 2.5 until then).

## 5. Display (map)

- **Trackers as dots or blobs, switchable** in the map's controls, to compare on the field:
  - Dot: at the most likely point, its size or opacity showing how sure (the 50 % area).
  - Blob: the 50 % area as a soft shape (the 90 % as a fainter one).
- **Lines, for the selected tracker only** (many trackers would make many lines): one towards each node that heard
  it in the last few seconds, opaque at the tracker and fading towards the node (so lines don't pile up on nodes),
  thicker for readings that count more. A node that should hear it and doesn't gets a small hollow marker.
- **What's real and what's guessed:** the readings themselves (the table in the Trackers section, the lines) are
  real; the dot or blob is the guess, drawn to look as sure as it is.

## 6. Replay and tuning

- The page replays a scan log (or a page recording) through the filter, with the model's settings editable.
- **Known answers come free:** buttons are devices too. Their adverts go through the same filter, and their true
  places are known (locked or FTM), so the error can be measured for any setting.
- The settings that place the buttons best become the defaults, checked against how the trackers look.

## 7. Using it in games

- Zones from the filter's chances, with hysteresis (in at 80 %, out at 50 %, say), so a player on the edge doesn't
  flicker. On the page first; in firmware later, if mechanics need it.
- Proximity mechanics ("close enough that the light turns on") stay local to one node and its own reading.

## Not pursued

- **Which channel an advert came on:** the controller's advertising report has no channel field (nor does NimBLE's
  discovery event), and the scanner's channel phase isn't exposed, so it can't be inferred reliably.
- **Following a connection from other nodes:** sniffers do it (access address, CRC init, hop pattern, timing), but
  it needs raw radio receive, which the C6's closed BLE controller doesn't offer. And a connected iTag stops
  advertising, so the other nodes would lose it.
- **Angle of arrival:** needs antenna arrays and tags that send direction-finding tones; iTags don't, and as far as I
  know the C6 can't receive them.
- **Faster tags:** configurable beacons (100 ms – 10 s) or ESPs as tags would give ten or more times the readings, if
  wanted later; everything above takes them as they are.

## Order

1. Reports (§1), after counting their size from a game's logs.
2. Model and filter in the page (§2, §3), with dots and blobs and the selected tracker's lines (§5).
3. Replay (§6), then the field calibration tried offline (§4).
4. Sack calibration and the trackers' levels (§4), with the Trackers section.
5. Zones (§7).

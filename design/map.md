# The map: FTM ranging between nodes, and placing them

Design and first build, 2026-12-08. Nodes (buttons, and ESPs running the same firmware) measure their distances to
each other with Wi-Fi FTM; the page lays them out from those distances, lets them be locked to real places, and
draws the devices they hear (`design/trackers.md`) among them. Not yet: game rules that use positions (a chest along
a line, points by how close it is to each end, the gate blown when the bomb reaches it), the flash log.

## What it's for

- **Buttons need a rough idea of where they are** for RSSI proximity to mean much on the map: a device "near Gate"
  is only useful if the map knows where Gate is.
- **Mostly stationary nodes** that settle into place by themselves, so setting up doesn't need GPS every game.
- **Locking** a node where it is, from its buttons in the page: where the map has it, or the phone's location while
  standing by it (stored as a distance from the origin). Dragging moves a node (to pop a folded part the right way round; a locked one stays locked where
  it's dropped, and the rest fit round it while it's held); "Free all" unlocks them all.
  Locking too early forces a misshapen layout, so for now the point is to watch the nodes range themselves into shape. The phone's location is asked for only when a control that needs it is used.
- **Mobile nodes** (a chest, a flag, a boss carrying an ESP), placed from their ranges to the others and allowed to
  move quickly.

## Ranging (src/ftm.c)

FTM measures the round trip of Wi-Fi frames between an initiator (a station) and a responder (an AP with the FTM
responder on). An AP beacons and takes airtime, and the C6 has one radio for Wi-Fi and BLE, so no node runs its AP
except for its own short turn, and every node knows when that is without any messages: the turns come from network
time and a list of nodes every node works out the same way.

- **The list:** every node whose place event says it can range (setting on, with its SoftAP MAC), that isn't known to
  be off (its power events), and that another node lists among its links in its latest status. The last rule leaves
  out buttons from an old log that nobody's linked to any more. In node-id order.
- **A full round** every 3 minutes of network time (from each multiple of 180 s): every pair once, n(n−1)/2 turns.
  Node j (in list order) is ranged by nodes 0..j−1, each in a turn of its own. The turns are spread evenly through
  the 3 minutes (2026-12-13; 4 nodes: one every 30 s, 10 nodes: every 4 s), so no node's scan or links lose a long
  stretch at once and the network has no ranging hole; Wi-Fi is up only around a node's own turns. A turn is never
  closer than the 2 s turn length: past about 19 nodes the round runs over 3 minutes and the next is skipped.
  **Range now** (a page, 3 s ahead) does every pair back to back instead, in place of what's left of the spread round.
- **A turn is 2 s.** IDF starts a session about 0.9 s after it's asked for (non-ASAP), then two bursts 100 ms apart:
  asking to result took 1.07 s median, 1.37 s at the 95th percentile and 2.15 s at most over 1829 sessions on four
  buttons (2026-12-11/12). (The aim was 200 ms turns; on the first hardware test IDF negotiated every session as
  non-ASAP, so every 200 ms turn missed.) Both nodes in a turn are busy for all of it: the initiator's station and
  the responder's AP are both up, and both hold their device scan.
- **A mobile round** every 15 s (half-way between multiples of 15 s): each mobile node in turn is the responder,
  and each of the others ranges it, if it has heard that node's BLE advert in the last 30 s (otherwise its turn goes
  unused). A spread full round's turns keep clear of the mobile rounds (a turn that would meet one waits for its
  end). If the mobile rounds leave no room between them (with 2 s turns, about 6 or more fixed nodes per mobile
  node), the full round runs back to back as before and the mobile rounds wait for it. A mobile round that's still
  running when the next comes due makes that one wait too.
- **Not straight after starting:** the rounds are at network times, which a node only has once it has a button
  link (the low-power timer drifts while it's off), and nodes are usually still being put in place then. So a node
  ranges only while it has at least one working button link, and after starting (or coming back on) it waits until
  it has 3 links and isn't still searching for more (the Coded scan or a connect attempt), or 60 s.
- **No Wi-Fi at all before the mesh forms:** the Wi-Fi driver isn't even initialised (`esp_wifi_init`, which ties
  it into light sleep) until the mesh has 3 links and 1 s more, or 30 s after boot, and not at all while ranging
  is switched off in the settings (`wifi_gate` in `mesh.c`; once set up it stays so if ranging is switched off). It
  used to be initialised at radio start and left stopped; both core dumps of 2026-12-10 (059a, 1052) were IDF's
  `vTaskStepTick` assert after an automatic light sleep ran past its wake time, every few seconds after a start, in
  that state (Espressif's advisory AR2024-006 describes resets from Wi-Fi initialised but not started with auto
  light sleep on the C6, in older IDF versions). Whether this stops them is to be seen on the buttons.
- **Per node:** Wi-Fi is started 300 ms before each of its turns and stopped after (kept up between turns that close
  up, as in Range now); as a responder
  its SoftAP (hidden, channel 11, beacons once a second, FTM responder on) is up from 150 ms before its slot to
  150 ms after, since the clocks agree only so well; the BLE device scan is held only while its own turns run (and
  no Coded scan starts then). Channel 11 keeps clear of BLE's advertising channels.
- **Each turn:** one FTM session (16 frames) to the responder's MAC on channel 11 (the station's own channel too),
  ended if there's no result 300 ms after the turn. On the first hardware test IDF negotiated every session as
  non-ASAP, starting about a second after it was asked for, with two bursts 100 ms apart, so every 200 ms turn
  missed; keeping the station on another channel made no difference. The result (distance, and the spread of the
  round trips as a guide to trust) goes out at once as a range
  item (`design/ble-protocol.md`, "Frames": scan reports, kind 1), through the same spreading as the device reports;
  a failure goes out too ("no answer"). Every node keeps the latest range per pair, for a page that asks.
- **To measure on hardware:** how long a session really takes (the turn length), how well the clocks agree
  (the AP's lead), the distance bias (the page has an offset to take off), and what the scan pause and Wi-Fi do to
  the BLE links. The constants are at the top of `src/ftm.c`.
- **Test rounds** (the page's "FTM test" setting, config byte 46 bit 4, or serial `t1`/`t0`; the same on every
  node): in place of the usual rounds, every 30 s each node in turn runs its AP for a slot and every other node
  ranges it, all asking at once, 20, 10-20, 50-70 or 100 ms after the AP comes up (each initiator its own random
  time in a range), the AP beaconing every 100 TU (IDF's least and default); each round tries the next ask time. Wi-Fi starts 1.5 s ahead. Each session's scan-log record
  says which (slog_ftm_t.test), and the bench's `ftmtest.py`, `ftmlog.py` and `ftmphase.py` compare success rates
  and when the first bursts came. Found on 2026-12-14 (1000 TU beacons, 4 nodes, about 1400 sessions, 98-99 % in
  every case): a session's first burst comes 10-20 ms after one of the responder's beacon times (AP up + k x 1024
  ms), never the AP's first, since the responder answers only once its AP is up; three initiators asking at once
  are all served, their first bursts about 340 ms apart; the two directions of a pair read the same within 30 cm.
  With 300 and 100 TU beacons the spacing shrank to about 100 and 35 ms. Asking before the AP is up is answered
  only by the initiator's retry, about 500 ms after its first ask (asking 1000 ms early mostly failed); asking 20 ms
  after it, with 100 TU, all three results came by about 300 ms after the AP came up (94 % ok). At most 15 of the
  16 frames give readings, typically 13-15, the same with the initiators overlapping or not.
  "Wi-Fi kept on" (config byte 3 bit 7, serial `k1`/`k0`) keeps the station started while ranging is on, to see
  with the Awake LED whether an idle station lets the chip sleep.
- **Timing in auto-off:** the game loop wakes for each of ranging's steps (`ftm_wake_in`) and when a result comes
  in, instead of its usual once a second there.

## Where a node is (the place event)

Set from the page (command 22), kept in NVS, and logged as event 19 at each start, on change and after every
snapshot: free, locked or mobile, a position (for a lock, or a free node's saved place) as cm east and north of the
map's origin, whether it can range, and its SoftAP MAC. Being an event, every node and every page has it, and a page
that opens later places the nodes the same. (Before 2026-12-09 it was a latitude and longitude: a button drops one it
still has at its next start, and pages ignore old events that carry one.)

## Where the map is (the origin)

Nothing stored in a button, the timeline or a log says where on earth the nodes are: their places are distances
from an origin that only each phone keeps (localStorage), so a log or a timeline shared from testing at home gives
away a position within a cell of the grid below, not which cell (about 135,000 of them within 50 km). The frame is
flat (metres east and north of the origin), so the layout needs no spherical maths and any size of network works.

- **Near a game field** (within 5 km of one in the page's list), the origin is that field's own point, so everyone
  there gets the same one. With no location (not allowed), it's the first field's.
- **Elsewhere,** a point on a 0.002° grid (about 220 m north-south, 185 m east-west here): the grid point that puts
  the nodes' middle nearest the phone, so everyone within about 100 m of the nodes gets the same one wherever the
  grid lines fall (the phone's own grid point when no node has a place).
- **Kept 4 hours** from when it was set, then worked out again the first time the page connects to a button (with
  the location only if the browser already allows it, never asking). So a phone used at home and then at the field
  doesn't keep the home origin.
- **By hand:** arrows step it by one grid step (the nodes then sit obviously on the right ground or obviously not),
  "From my location" works it out again (asking for the location), and "Field" sets the field's.
- The satellite view and this phone's dot are the only things that use it.

## The layout (docs/map.js)

- **Frame:** metres east and north of the origin (above); the place events keep positions in cm in that frame.
- **Distances:** per pair, the latest range each way, averaged, less both nodes' own offsets (below) and the
  offset set in the page (one for every pair, a last adjustment by hand). Ranges older than
  20 minutes are dropped (a minute for a pair with a mobile node).
- **Solving:** each node in turn moves to where its neighbours, at their measured distances, put it on average
  (stress majorization one node at a time, which only ever lowers the total error), many times a second. Locked
  nodes don't move. A new node, or a layout more than 3 m off on average, starts again from classical MDS (the shape
  that fits all the distances at once, missing pairs filled in by the shortest way round), turned and mirrored to
  match the locked nodes or what's shown, so the solution doesn't jump to a mirror image.
- **Mobile nodes** are placed from their ranges to the others, but don't move them: they're expected to move, and
  their ranges (taken while moving, often with someone in the way) mustn't make the stationary nodes wander.
- **Shown:** free nodes move towards the solution slowly (a quarter of the way each half second) and mobile ones
  quickly, so one odd round doesn't throw the stationary ones about.
- **Mirror images and turns:** distances can't tell them apart, so until two or three locked nodes fix it, "Turn" and
  "Flip" move the unlocked nodes by hand, and the solver carries on from there. "Save layout" stores where the
  unlocked nodes are, as where they start next time.
- **Satellite view:** Esri World Imagery tiles (needs internet), placed by the origin. (Tile requests tell Esri
  roughly where the map is, as any map does.)
- **Nodes are drawn** in their owner's colour (light grey uncaptured, dark not heard from), with a ring filling
  round one being taken (the target team's colour, as the overview's timers), and Identify in a selected node's
  buttons, to tell which is which on the ground.
- **This phone:** a dot, its accuracy and the way it faces (Chrome on Android's absolute orientation, or Safari's
  compass heading after a tap; the GPS course when moving otherwise), whenever the browser already allows the
  location: checked without asking (Permissions API), and followed only while the map is open. Asked for only by
  turning Satellite on (refused, the view shows without the dot), Lock at my position and From my location.
- **Devices** (before 2026-12-09; now `design/locating.md`): each reading gives a rough distance from that node (path loss: −70 dBm at 1 m (an iTag measured by a phone read −60 to −80), exponent 2.5, 0.5–80 m),
  and the device goes where those distances fit best, starting from where it was (the same majorization as the
  nodes). Each reading is weighted by amplitude (10^(dBm/20)): a loud one only happens close by, so it pins the
  device near that node; a weak one could be far or blocked, so it counts for little, but still keeps the device
  from sitting on that node. And by freshness: a button resends a value at least every 10 s while it hears the
  device, so a value older than 12 s means adverts are being missed, and it fades out (over about 6 s) until the
  button says "gone" at 15 s. A device heard by one node only sits on a circle round it, the side it was on.
  Shown easing towards that place, with a time constant of about 0.4 s when its loudest reading is −60 dBm or
  stronger, up to 2.5 s at −90 dBm, longer as that reading goes stale. Rough by design; ESPs with FTM are for
  anything that needs better.
- **The firmware's peak** (before 2026-12-09) was the loudest advert in 3 s, but an iTag advertises every 3.5 s, so each value was
  usually a single advert (scattered ±5–10 dB). The weighting and easing above were what smoothed it.

## Calibrating (Calibrate, in the map)

Each radio adds its own delay to every range it's in, often tens of metres' worth, so a pair reads about the true
distance plus both nodes' offsets. Scale (the crystals, tens of ppm) doesn't matter. With all the nodes in a pile
(within about a metre), every pair's true distance is about the same (taken as 0.5 m), so each pair gives the sum
of two offsets, and least squares over all the pairs gives each node's own (three or more nodes; two just split
it evenly). The page asks for a full round, waits for it, shows the offsets and the worst pair's misfit (large:
one wasn't in the pile), and on OK sends each node its offset (command 24). It's one of the node's settings (config
byte 48, in its NVS; also editable by hand in its settings), so every page takes the same offsets off; ranges stay
raw in the reports (and in a log, later). Only the node itself holds its offset: nothing from another node changes
it. FTM runs at +10 dBm (Wi-Fi's default is about +20), which also overloads a close pile less; a pile with
the nodes about a metre apart is better than one with them touching.
Calibrating again replaces them.

## Later

- Game rules from positions: a mobile node's place along a line between two nodes (a chest pushed towards a gate),
  points by how close it is to each end.
- Better device placement: ranges from path loss with the near/far reasoning (a device loud at a far button isn't
  near this one), fitted with the node positions.
- The flash log: built (`design/logging.md`); replaying a game from it, later.

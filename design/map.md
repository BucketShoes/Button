# The map: FTM ranging between nodes, and placing them

Design and first build, 2026-12-08. Nodes (buttons, and ESPs running the same firmware) measure their distances to
each other with Wi-Fi FTM; the page lays them out from those distances, lets them be locked to real places, and
draws the devices they hear (`design/trackers.md`) among them. Not yet: game rules that use positions (a chest along
a line, points by how close it is to each end, the gate blown when the bomb reaches it). (The scan log, built since,
records every session: `design/logging.md`.)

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
responder on). An AP beacons and takes airtime, and the C6 has one radio for Wi-Fi and BLE, so Wi-Fi runs only in
short windows, and every node knows when they are and what to do in them without any messages: it all comes from
network time and a list of nodes every node works out the same way.

- **The list** (from 2026-12-24): every node whose latest STATUS saying it ranges (flags bits 4-5,
  `design/ble-protocol.md`: fixed or mobile) is no older than 30 min by its network time, as of the last multiple of
  10 min of network time. So it grows as soon as such a status arrives (from the next window), and shrinks only at
  those 10-min marks, the same on every node with the same statuses. A node posts a status at least every 29.5 min
  (`main.c`, the same event as on any change), so one that's still here never expires; one that's gone (powered
  off, out of range, flat) needs to say nothing: it drops out 30-40 min after its last status. A node whose latest
  status says it doesn't range keeps its place in the list while it's in it, but nobody calls it. Calling needs its
  SoftAP MAC, from its place event (one per node). In node-id order, this node by its own statuses too. (2026-12-23
  only: place, power and status links, as of 15 s before.)
- **Radio schedule** (from 2026-12-24; the page's Radio schedule section, inside Map, `config_t` version 11, 9 and 10 being
  trials of it): one for the whole network. Every node keeps the newest change any node has made (by its network
  time in ms, then node id), adopts it into its own settings when another node's settings event brings it (logged as
  a settings event), and follows it at once. Settings:
  - **FTM ranging:** auto (both ways if the both-ways window is 1600 ms or less, so up to 8 nodes; one way beyond),
    one way, or both ways. One way, windows 2i and 2i + 1 share an order and take the two ways in turn.
  - **Tracker period length:** the network's period (how long each lasts, not a spacing), any number of ms
    (100-60000; default 1000). The tracker scan is made of these, and each is one scan report and one scan-log record on every node, the same stretch of network time on all of
    them, so their RSSIs compare. 3550 ms covers a whole advert interval of a tracker advertising every 3.5 s.
  - **Tracker periods per window:** the tracker scan (BLE, Wi-Fi stopped) before each FTM window, in periods (1-60;
    default 1): e.g. 1 x 3550 ms for a low rate, 8 x 1000 ms for trackers heard in finer steps.
  - **Mesh scan every:** a 600 ms Coded scan for other nodes once a cycle of this many windows; blank (0) is auto,
    the most windows that keep a cycle within 15 s (at least 1).
  - **Mesh scan phase:** Insert (600 ms of its own at the cycle's start), FTM (in place of the cycle's last window:
    at least 2 windows a cycle then), or Tracker (during the first tracker scan, which hears less for those 600 ms).
- **Cycles:** on network time, in epochs of 2^24 ms (4.66 h: the schedule comes from the low 24 bits; the last cycle
  of each epoch is cut short, and a window that wouldn't fit is left out). From each epoch's start, cycles back to
  back, each the mesh scan, then k slots of the tracker scan and an FTM window. A window is 60 ms (the first round's
  start), the rounds of 100 ms (below) and 100 ms more: 160 + rounds x 100, with n nodes (n odd: n + 1) n - 1
  rounds per way. So with the mesh scan inserted, 4 nodes both ways and 1 x 1000 ms: 760 ms windows, 8 a cycle,
  cycles of 14680 ms; 5 nodes both ways and 1 x 3550 ms: 1160 ms windows, 3 a cycle, 14730 ms. Every node in a window
  holds its tracker scan from zero to the window's end; the reports and the scan log's spans are the tracker scan's
  periods (and the inserted mesh scan as one), so a period never straddles a window. A node that comes to a window
  more than 100 ms after zero (woken late, or the clock jumped) sits it out. A change (settings or the list) applies
  at once to whatever is due next; a window under way is finished, and a node never starts a window less than 1 s
  after its own last window ended (a workaround for an IDF use-after-free, not a feature: `ftm.c`), so with a tracker scan under 1 s it ranges in every
  other window. A node that hears of a change late still keeps to that.
- **Mesh scans** (`ble.c`): while a node is in a schedule, its mesh scans are the schedule's; the scan's own timer
  (every 15 s or so) starts none, except for a minute after start-up and while the node has no mesh links and for a
  minute after, when it runs every 3 s so the mesh fills out quickly.
- **In a window:** every node is an AP (hidden, beacons every 100 TU, FTM responder on) and a station at once, from
  zero to the window's end, and they range each other in lockstep rounds of 100 ms, every pair both ways (or one way: Radio schedule, above): the circle
  method on the node list put in a fresh random order each window (shuffled from the window's number in its epoch and
  the epoch, so every node has the same order). In a round a node initiates to its partner, responds, or (odd counts) sits it out; with n nodes
  (n odd: n + 1) there are 2 (n - 1) rounds. Each call is 5 ms into its round, or later if the session before it ran
  over.
- **Channels:** each node's AP sits on a home channel, 1, 6 or 11 by its place in the order, and never moves while
  it may be responding. A session to a responder on another channel than the initiator's own AP is a single burst
  of 8 frames (IDF's "ASAP"), reported about 35 ms after the call, or 60-80 ms when frames were missed. A two-burst
  session (both on one channel) can have its report written after it has ended, into freed heap: the crashes of
  2026-12-15/16. So an initiator whose target shares its home moves only its own AP to the next home channel just
  before calling (about 2 ms) and back home after. Nothing is recoloured across the network. Pairs on one channel in
  one round share it by CSMA: on 2026-12-17 two pairs at once on one channel ranged as well as one pair alone. At distance (2026-12-18 to 12-20, 173k sessions, `%USERPROFILE%\button\bench\analysis\csma`) too: alone, two at once on one channel and two on adjacent channels succeeded alike at every RSSI; below -80 dBm hardly any succeed (1-4 %), -80 to -75 about half, above -70 75-82 %. A
  responder serves one initiator at a time (whoever called first, about 90 % of the time once the calls are 10 ms or
  more apart); the rounds keep that from happening.
- **Failures:** a session not reported 85 ms after its call is ended, and its report (status 6) waited for up to
  30 ms; after any session with no result, the next call waits at least 40 ms. The crashes of 2026-12-15/16, and
  the one in the overnight test of 2026-12-17 (in about 158,000 sessions, with a 70 ms deadline), came just after
  such ends. About 13 % of
  sessions end this way, mostly the 85 ms deadline with no reply at all (one pair alone as often as two at once).
- **Own kind skipped when late:** a call to a node of this node's own kind (both fixed, or both mobile: the ranges
  that are least use to the map) isn't made when even a session with every frame (40 ms) started now couldn't be
  done by the next round's call time, when its target has its next session (in the window's last round: by the
  window's end). The session is never started, so nothing is ended. Calls to the other kind are made late. The fresh order each window spreads which pairs that
  hits.
- **The log:** per window, the order, this node's home and its calls (target, planned time, channel, own kind);
  per session, the call, the planned time, the result and its status; an end at the deadline, a skip, and the
  window's count of calls made. Each session's scan-log record has the time from the call to the result.
- **Not straight after starting:** the rounds are at network times, which a node only has once it has a button
  link (the low-power timer drifts while it's off), and nodes are usually still being put in place then. So a node
  ranges only while it has at least one working button link, and after starting (or coming back on) it waits until
  it has 3 links and isn't still searching for more (the Coded scan or a connect attempt), or 60 s.
- **No Wi-Fi at all before the mesh forms:** the Wi-Fi driver isn't even initialised (`esp_wifi_init`, which ties
  it into light sleep) until the mesh has 3 links and 1 s more, or a link and 30 s after boot, and not at all while ranging
  is switched off in the settings (`wifi_gate` in `mesh.c`; once set up it stays so if ranging is switched off). It
  used to be initialised at radio start and left stopped; both core dumps of 2026-12-10 (059a, 1052) were IDF's
  `vTaskStepTick` assert after an automatic light sleep ran past its wake time, every few seconds after a start, in
  that state (Espressif's advisory AR2024-006 describes resets from Wi-Fi initialised but not started with auto
  light sleep on the C6, in older IDF versions). The same assert was back on 2026-12-27 on 059A, 1052 and 5DFE, 30.5
  to 31 s after a start, as the driver was set up, so light sleep is now blocked from there until the first window is
  over.
- **Each session:** the result (distance, and the spread of the round trips as a guide to trust) goes out at once
  as a range item (`design/ble-protocol.md`, "Frames": scan reports, kind 1), through the same spreading as the
  device reports; a failure goes out too ("no answer"). Every node keeps the latest range per pair, for a page that
  asks.
- **Found before the slots (2026-12-14, test rounds, 4 nodes, all on one channel):** IDF negotiates every
  session on the responder's own channel as non-ASAP: a
  session's first burst comes just after one of the responder's beacon times, never the one as its AP comes up,
  since the responder answers only once its AP is up; then two bursts of 8 frames 100 ms apart. Several initiators
  calling at once are all served, their first bursts about a third of a beacon interval apart (about 340, 100 and
  35 ms with 1000, 300 and 100 TU). A call before the responder's AP is up is answered only by the initiator's
  retry, about 500 ms after its first (1000 ms early mostly failed). With 100 TU and calls just after the AP came
  up (`AP_START` about 5 ms after `esp_wifi_set_mode`, the station already running), sessions whose reply came
  within 20 ms of the AP's start mostly failed with "no valid measurements" (39 of 109), later ones under 1 %; the
  results came by about 300 ms after the AP's start, a few (the retry) up to about 1 s. At most 15 of the 16 frames
  give readings, typically 13-15. The two directions of a pair read the same within 30 cm. A started station stops
  light sleep altogether (0 sleeps in 4.5 h), so it's started only for the windows.
- **Timing in auto-off:** the game loop wakes for each of ranging's steps (`ftm_wake_in`: zero, each call, a
  session's deadline, the window's end) and when a result comes in or the station starts, instead of its usual once a second there.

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

- **Never moved by itself near things:** while the phone is within 4 km of the origin or of any placed node, the origin
  stays, however long ago it was set. A network can be kilometres across, and an origin that moved while someone walked
  round it would put the nodes placed after wrong to the ones before.
- **Worked out again** when the phone is further than that from all of them (it's connected to a node, so the origin is
  one from another place). "Bring nodes here" moves the origin to the phone, and those nodes' places to around it.
- **Never far from the nodes:** a place counts only if it's within 2 km of the origin or of another place that does. One
  further off (left from another field) is ignored, and none is saved: it would say where the origin, maybe someone's
  home, is on the earth to anyone who knows where the node stands.
- **Near a game field** (within 2 km of one in the page's list), the origin is that field's own point, so everyone
  there gets the same one. With no location (not allowed), it's the first field's.
- **Elsewhere,** a point on a 0.002° grid (about 220 m north-south, 185 m east-west here): the grid point that puts
  the nodes' middle nearest the phone, so everyone within about 100 m of the nodes gets the same one wherever the
  grid lines fall (the phone's own grid point when no node has a place).
- **Checked every 4 hours,** the first time the page connects to a button after that, with the location only if the
  browser already allows it (never asking). Without a location the one there is stays.
- **By hand:** arrows step it by one grid step (the nodes then sit obviously on the right ground or obviously not),
  "From my location" works it out again (asking for the location), and "Field" sets the field's.
- The satellite view and this phone's dot are the only things that use it.

## The layout (docs/map.js)

- **Frame:** metres east and north of the origin (above); the place events keep positions in cm in that frame.
- **Distances:** per pair, the latest answered range each way, averaged by weight, less both nodes' own offsets (below) and the
  offset set in the page (one for every pair, a last adjustment by hand). Ranges older than
  20 minutes are dropped (a minute for a pair with a mobile node). A try with no answer (16-20 % of them in the buttons'
  logs to 2026-12-29, more in the field) doesn't drop the last distance: its weight falls by 30 % for each one since, down to 5 % (`rangeW`).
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
  round one being taken (the target team's colour, as the overview's timers), a thin white circle instead round one pressed
  but not being taken (locked out, say), and Identify in a selected node's
  buttons, to tell which is which on the ground.
- **Between nodes** (`links` in `docs/map.js`; kept in the browser): what the lines show. Ranges (red when the map has
  the pair more than 3 m off its measured range), the distance (and, 1 m or more off it, the distance that fits), how many of the last 20
  ranging tries each way got an answer (only those heard live by this page), the BLE links (signal at each end and
  PHY, as of each node's latest status), or nothing. Free nodes are laid out from the same ranges, so a range
  that doesn't fit is one the others contradict; with the nodes locked where they really are, it's the ranging error.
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
it evenly). The page waits until every node has been the responder once (slots, above), shows the offsets and the worst pair's misfit (large:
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

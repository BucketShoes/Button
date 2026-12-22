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

- **The list:** every node whose place event says it can range (setting on, with its SoftAP MAC), that isn't known to
  be off (its power events), and that another node lists among its links in a status. The last rule leaves out
  buttons from an old log that nobody's linked to any more. In node-id order. From 2026-12-23 it is taken as it was
  15 s ago by the events' own network times (each node keeps a short history of each peer's place, power and status
  events), this node by its own events too, so every node changes at the same moment however late an event reached
  it. A node joins 15 s after the first status of a node already in the network that lists it as a link (posted when
  its links change, on the network time they now share; a catch-up from before can't list it), and leaves 15 s after
  the last status listing it is replaced by one that doesn't, or 15 s after its own power-off event.
- **Radio schedule** (from 2026-12-23; the page's Radio schedule section, config_t version 9, the span from 10): one for the whole
  network. Every node keeps the newest change any node has made (by its network time, then node id), adopts it into
  its own settings when another node's settings event brings it (logged as a settings event), and follows it from
  15 s after it was made. Settings:
  - **Ranging:** auto (both ways if the both-ways window is 1600 ms or less, so up to 8 nodes; one way beyond), one
    way, or both ways. One way, windows 2i and 2i + 1 share an order and take the two ways in turn.
  - **Device scan span:** the length of a span of the BLE device scan, any number of ms (100-60000; default 1000):
    a scan-log record each. 3550 ms covers a whole advert interval of a tracker advertising every 3.5 s.
  - **Spans per window:** how many spans of the device scan between windows (1-60; default 1), so the time spent
    scanning against how often it's put down.
  - **Button scan every:** a 600 ms Coded scan for other buttons after every this many windows; blank (0) is auto, as
    many as fit in 15 s with the Coded slot itself (at least 1). The scan's own 15 s timer starts none while a node is in a schedule, apart
    from its first minute after start-up (every 3 s).
- **Cycles:** back to back on network time from 0, each k slots (a Wi-Fi window then the device scan with Wi-Fi
  stopped) and then the Coded slot. A window is 60 ms (the first round's start), the rounds of 100 ms (below) and
  100 ms more: 160 + rounds x 100, with n nodes (n odd: n + 1) n - 1 rounds per way. So 4 nodes both ways with
  one 1000 ms span: 760 ms windows, 1760 ms slots, 8 per cycle, cycles of 14680 ms; 5 nodes both ways with one
  3550 ms span: 1160 ms windows, 4710 ms slots, 3 per cycle, cycles of 14730 ms. (Until 2026-12-23: slots of a window rounded up to whole
  seconds then 1 s, 8 s until 2026-12-22.) Every node in a window holds its BLE device scan from zero to the window's
  end, and the scan log's spans follow the schedule (a window, each span of the device scan, the Coded slot), so each
  is all scanning or all not. A node that comes to a window more than 100 ms after zero (woken late, or the clock
  jumped) sits it out. When the schedule changes (settings or the list) everything moves at once: a window under
  way is finished, and one starting less than 1 s after the last one's end is sat out (only at a change: with
  short spans, windows are closer than that in a steady schedule).
- **In a window:** every node is an AP (hidden, beacons every 100 TU, FTM responder on) and a station at once, from
  zero to the window's end, and they range each other in lockstep rounds of 100 ms, every pair both ways (or one way: Radio schedule, above): the circle
  method on the node list put in a fresh random order each window (shuffled from the window's number in the schedule,
  so every node has the same order). In a round a node initiates to its partner, responds, or (odd counts) sits it out; with n nodes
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
  it into light sleep) until the mesh has 3 links and 1 s more, or 30 s after boot, and not at all while ranging
  is switched off in the settings (`wifi_gate` in `mesh.c`; once set up it stays so if ranging is switched off). It
  used to be initialised at radio start and left stopped; both core dumps of 2026-12-10 (059a, 1052) were IDF's
  `vTaskStepTick` assert after an automatic light sleep ran past its wake time, every few seconds after a start, in
  that state (Espressif's advisory AR2024-006 describes resets from Wi-Fi initialised but not started with auto
  light sleep on the C6, in older IDF versions). Whether this stops them is to be seen on the buttons.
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

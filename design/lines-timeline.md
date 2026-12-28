# Lines (tug-of-war, forge-a-path) and the timeline

Agreed design, 2026-11-25. Stages 1 and 2 built. The map is out of scope for now.

## Stages

1. **Time base and synced identify** (built): 64-bit network time carried across deep sleep by the LP timer;
   "identify all" starts at network time + 1 s, so how together they flash shows how well the clocks agree.
2. **Lines** (built, not yet tested on buttons): as below. Line id: a CRC of the forming buttons' ids (the same
   on every one of them, and different for different sets), or random from the page. The demo shows lines in the
   page but its holds don't follow the rule.
3. **Timeline** (in progress: the log and the event stream are built; see below).

## Time

- **One counter:** network ms, 64-bit inside a button, forward-only (everyone moves to the furthest-ahead clock it
  hears). Frames and items carry the low 32 bits. Calendar time, where wanted, is worked out by the page from
  "how long before now".
- **Carried across deep sleep** and every reset but a power-on, by the LP timer (RC oscillator: about a percent). It
  counts only the time since the last loop pass, or since going to sleep: until then it's the button's own clock.
  A power-on starts from 0 until it hears a button further ahead.
- **Assumption:** at least one button stays on (or in deep sleep, carrying the time) through a game. If every
  button has a power-on reset, time starts again from 0, and older log records are "from the future": shown as
  not tonight.
- **Jumps:** a button that ran alone and then joins a network jumps forward. Only a jump of a minute or more is
  logged (a "time jumped by Δ" record), so the page can shift that boot's earlier records; the small corrections
  from drift aren't logged.
- **Sync quality:** frames carry the time they were built, not sent, so links differ by up to a connection
  interval per hop. To measure with identify all, then improve with a ping round trip before playing music
  together (needs about 1 ms).

## Lines

- **Membership:** each button has a line id (0 = independent) and an index. Several lines and independent buttons
  can share a network. A line of one is independent.
- **Line id:** random (16-bit), so two parts of a split network that join don't collide. Its colour (identity only,
  for the forming flash, "LinE", and the page) is the id mod a palette of 8–16 hues, picked to avoid the team
  colours. Team colours stay as each button has them ("team 1 is team 1").
- **Per line:** type (tug-of-war or forge-a-path); each end's team (1, 2 or none: none at an end means a finished
  line can't be taken back from that side); retake time and advance time (both default 30 s).
- **Rule:** team T can capture node i if T owns a neighbour (an end's team counts as a virtual neighbour beyond it)
  and T doesn't own node i. Forge-a-path: a node once owned isn't captured again (as an infinite retake time).
- **Lockout:** a node just captured can't be taken back for the retake time; a node that just became the next one
  along can't be taken for the advance time. Network time from its neighbour's capture, so every button agrees.
- **Displays:** can't be captured: "--:--" on both. Can be (after its lockout, or counting down to it): the time on
  the display of the team that can capture it, the other blank (counting down while locked out).
- **Denied:** a press that can't capture gets a short denied sound and flash and otherwise nothing: no build-up,
  no capture. The display says "nEEd" and the index of the node that team needs. Holding still goes on to the
  pause, reset and power-off at the usual times. (Check the existing game-pause press behaviour for a conflict.)
- **Mode while in a line:** teams-only (no clocks). Back to its own mode when it leaves.
- **Start owners:** each button's existing start-team setting. A new line defaults to half team 1, half team 2,
  the middle one random when odd; the page can change it.
- **Lenient:** a capture checks the last known owners. A neighbour never heard from, or stale, doesn't block.
  Nothing is undone later. The page warns when the network is out of date. Admins can set an owner the rules
  wouldn't allow, after a yes/no warning.

### Forming a line without the page

- **Hold them together** (a stack pressed at once, or everyone holding): each button sees the others holding in
  their hot items. While two or more hold at once, they flash a shared random colour on a shared beat (network
  time). The ones whose hold-resets land within ±1 s of each other form a new line, numbered in node-id order;
  the admins put them on the field by the number each shows.
- **A hold-reset alone** leaves its line.
- **On joining:** "LinE" / "1  3" (line 1, 3rd) for 20 s, in the line's colour. A quadruple tap shows it again.
- **A check of the order:** a sweep down the line, repeated for 20 s.

### Page

- Lines grouped, with type, end teams, retake and advance times.
- Add and remove buttons, reorder (click to reorder, click to lock).
- Only strict straight lines in the UI. Anything else in the data is shown as independent buttons.

## Timeline

Revised 2026-12-03. Built so far: the log, the event stream, and the page (rows, who's-winning strip, the state at a
moment, a round's summary, an event list) and rewind. Not yet: hot
items replaced.

### Agreed

- **Records** describe what happened, not whether it was allowed: a capture is a capture, whether the network was
  out of date or a prop drove it (later: contacts or a potentiometer on a flag or quest item; servos).
- **Every button logs every button's events,** so a phone connected to any one button at the end of a game sees
  the whole game on every button.
- **Small records** (about 7–11 bytes): the log reaches the page over BLE Coded, at under 5 KB/s while the rest of
  the network traffic runs. A node id is in the flash record, since a ring holds everyone's events; on air the
  item already carries its origin.
- **Time is network time,** which only moves forward to the highest clock heard: whoever counted the most is the
  least time that really passed, and everyone else fits around that. No wall time.
- **Event identity:** the origin and its network ms, unique per origin (a second event in the same ms goes 1 ms
  later). No sequence number.
- **Snapshots** carry their whole time; every other record carries the low 24 bits (a 4.66 h window), placed as
  the first time at or after the record before it from the same origin. A button writes a snapshot before an event
  when its last one is 30 min old, so its records are never far apart. Snapshots are also written at every start,
  reset, settings change, line change and hold-to-pause, so the page never rebuilds across a mode change.
- **Catch-up has no time limit:** a sender looks through its own log and sends what's missing, for each origin
  starting at one of its snapshots. A button's catch-up goes back 64 KB of log at most (size, not time).
- **Hot items were replaced** by snapshots and events (built 2026-12-05), with status, settings, lines and admin
  actions as events too (`design/event-sync.md`).
- **Events, game state first:** capture, owner set (by an admin), clock set, start, pause, game pause, game
  resume, win, win undone. Then hold started, hold released (with the held time: "released at 2.3 s"), power,
  start (boot), time jumped. A settings change is a snapshot, with no detail of the settings.
- **Page:** events heard live go into the timeline, so someone watching never needs a download. Otherwise the page
  gets everything since each button's latest snapshot, with buttons to get the last hour, or everything. (From
  2026-12-17 the rest comes by itself, behind the live events, instead of by the buttons: "As built".)
- **Rewind** is mostly the page: pause all, set every button to the state at the chosen point, resume all at once.
  The setting shows in the timeline as admin changes: owners, clocks, line lockouts and running. Settings like
  colours and idle times are left alone. Everything is still logged.
- **Display:** a row per button, time across, bars in the owner's colour, hatched while paused, grey while
  unknown; marks for the other events; a strip above for who's winning (buttons owned per team, or a line's
  frontier); zoom and scroll. Tonight by default: everything since the last long gap; older nights hidden.
- **Rounds** aren't configured: pick a range (e.g. where the round started and ended) and the page gives time owned
  per team (while running), captures, swaps and the longest time owned by one team without a change, per button and
  per team. (Owned: the team's colour on it; not the lid being pressed, which is a hold.)

### As built

- **Storage** (`src/tlog.c`): a 128 KB `timeline` partition in the unused flash after the coredump (about 12k
  records; the audio partition may be cut later for more). A ring of 4 KB sectors; each header has its sequence
  number and the network time it was opened. Record: u8 length, u16 origin, u24 time, u8 type, payload (a
  snapshot: the high 40 bits of its time first). At a start, a scan finds each origin's newest event and its last
  8 snapshots.
- **Event stream** (`src/mesh.c`, "events"): stream 4, ordered per origin. Each link has a cursor in the log and
  sends what it reads that the peer hasn't got; live events are the cursor reaching the end of the log. A new
  event summary frame says what each side has (per origin, the newest event time). For each origin a cursor sends
  only in sequence: after reading one the peer already has, or from a snapshot. As for state, an origin's events
  aren't relayed to a button that hears it directly; a button's summary after its links change puts the cursor
  back if it turns out to be missing some.
- **Events** (`src/main.c`, "timeline"): most come from comparing the game state with what was last logged, so
  every path that changes it is covered. A capture implies running and out of any game pause; a win stops it; a
  game resume runs it if it was running.
- **The page's download** (2026-12-17): live events start at each origin's latest snapshot (or where the page's copy of it ends, if that's newer: from 2026-12-20, also for a page that has an older copy), so the current state
  shows at once. Older ones follow by themselves, newest first: whenever a link becomes the page's active one it
  asks that button for the last hour, then the 2 h before that, 4 h and so on, a window at a time, back to where its
  copy is already complete, or until the button says it holds nothing older (`design/ble-protocol.md`,
  "Backfill"). The button sends them when live has nothing for that link, up to 3 frames in flight on it (of the link's 4). Complete: up to a minute before now while a
  finished download's link is still the active one and up, saved with the events; cut off part-way, the next link
  starts again from now. The Get buttons it replaced never brought much: a start point could only be one of the
  last 8 snapshots remembered per origin (hours back), and the one cursor going back held up the live events
  while it ran. The page keeps 50,000 events a button in IndexedDB (it was 6000 in localStorage), with Export
  and Import in the event list to keep a copy elsewhere.
- **After a power-on**, network time starts from just after the newest event in the log, not 0, so this
  button's events stay in order. The time it was unpowered is lost until it hears a button further ahead.
- **A network time jump only changes the stamps** used to say when things happened. A button keeps track of
  everything in its own ms: a network stamp it hears (a neighbour's "owner changed at" for the line lockouts, a
  hold's start for forming a line) is turned into "that long ago by this button's clock" once, when heard (again
  after its own network time jumps), and its own are turned back into network ms only to be sent. Jumps are added
  up and logged once they come to 1 s, so the page can work out how long ago each button's earlier events were:
  the network time since, less that button's jumps since.
- **Rewind** (`docs/timeline.js`, and command 21 in the firmware): pick a moment (tap, then by steps that follow
  the zoom, or to the event before or after), and the page sends a game pause to all, then each button its own
  state then: owner, winner (so a win is undone), clocks, whether it runs at the resume, and how long it had been
  owned by its owner, running (its line lockouts carry on from there). The game stays paused until Resume game. Each button
  logs it as a snapshot with the cause "rewind", so the timeline shows what really happened and then the rewind.
  It goes anywhere in the log: across a reset it just sets the state back; across a settings change it also puts
  back the mode and the count direction (in the snapshots), keeping the button's other settings as they are now
  (the log has no settings detail). Refused across a line change (line membership isn't in the log). A button
  whose state isn't known at that moment is left as it is.
- **Line lockouts are game time:** they count the time the button has been owned by its owner while running, like a
  clock, so they hold while it's stopped or game-paused, and a rewind sets them as it sets the clocks.

# Lines (tug-of-war, forge-a-path) and the timeline

Agreed design, 2026-11-25. Stages 1 and 2 built. The map is out of scope for now.

## Stages

1. **Time base and synced identify** (built): 64-bit network time carried across deep sleep by the LP timer;
   "identify all" starts at network time + 1 s, so how together they flash shows how well the clocks agree.
2. **Lines** (built, not yet tested on buttons): as below. Line id: a CRC of the forming buttons' ids (the same
   on every one of them, and different for different sets), or random from the page. The demo shows lines in the
   page but its holds don't follow the rule.
3. **Timeline** (started 2026-12-02: the flash storage is built; the transport has open questions, below).

## Time

- **One counter:** network ms, 64-bit inside a button, forward-only (everyone moves to the furthest-ahead clock it
  hears). Frames and items carry the low 32 bits. Calendar time, where wanted, is worked out by the page from
  "how long before now".
- **Carried across deep sleep** and every reset but a power-on, by the LP timer (RC oscillator: about a percent).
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

Revised 2026-12-02. "Proposed" marks what isn't agreed yet.

### Agreed

- **Records** describe what happened, not whether it was allowed: a capture is a capture, whether the network was
  out of date or a prop drove it (later: contacts or a potentiometer on a flag or quest item; servos).
- **Every button logs every button's events,** so a phone connected to any one button at the end of a game sees
  the whole game on every button.
- **Small records** (about 7–11 bytes): the log reaches the page over BLE Coded, at under 5 KB/s while the rest of
  the network traffic runs. A node id is in the flash record, since a ring holds everyone's events; on air the
  item already carries its origin.
- **Storage** (built, `src/tlog.c`): a 128 KB `timeline` partition in the unused flash after the coredump
  (about 15k records; the audio partition may be cut later to make room for more). A ring of 4 KB sectors; each
  sector's header has the full 64-bit network time when it was opened; records are a length byte and the record.
- **Time in a record:** the low bits of absolute network time, not a delta from the record before. A ring holds
  records in the order the button heard them, and a relayed one can come after a newer local one. The high bits
  come from context: the sector's time, and a time record whenever the low bits' window would run out.
- **Events, game state first:** capture, owner set (by an admin), clock set, start, pause, game pause, game
  resume, win, win undone. Then hold started, hold released (with the held time: "released at 2.3 s"), reset,
  power on and off, auto-off, boot, time jumped, joined line, left line, and settings saved (no detail).
- **Snapshots:** the whole game state of one button (owner, flags, winner, both clocks, mode, count up) at a
  reset, after settings are saved, and on joining or leaving a line, so the page never rebuilds across a mode
  change. They're also the checkpoints a download starts from.
- **Page:** events heard live go into the timeline, so someone watching never needs a download. Otherwise the page
  asks the button it's connected to for everything since the latest checkpoint, with a button to fetch further
  back (e.g. "from 1 h ago").
- **Rewind** is mostly the page: pause all, set every button to the state at the chosen point, resume all at once.
  The setting shows in the timeline as admin changes. For now only owners, clocks, lockouts and running; no rewind
  across anything more than captures, pauses and wins (undoing a win included). Everything is still logged, for
  doing more later.
- **Display:** a row per button, time across, bars in the owner's colour, hatched while paused, grey while
  unknown; marks for the other events; a strip above for who's winning (buttons held per team, or a line's
  frontier); zoom and scroll. Tonight by default: everything since the last long gap; older nights hidden.
- **Rounds** aren't configured: pick a range (e.g. where the round started and ended) and the page gives time held
  per team, captures, swaps and the longest hold, per button and per team.

### Transport (proposed)

- **The state streams can't carry events.** Hot, status and config are latest-wins at every hop. A button keeps
  only the newest item per origin and stream, and a link sends whatever is newest when its turn comes, so an
  earlier version still waiting is replaced. A resync after a dropped link also sends only the newest. So a quick
  hold-then-capture, or anything during a drop, can be skipped, and a clock set by an admin looks the same as a
  running clock. Only the command stream is in order and exactly once (each admin's last 8, in RAM).
- **An event stream, in order per origin,** like commands but kept in the flash ring instead of RAM. A button's
  summary carries, per origin, the newest event it has; a neighbour sends what's missing, oldest first, from its
  ring. After a partition the buttons resync on their own, which may take a while.
- **Catch-up window:** events more than 30 min old aren't passed between buttons. An admin can ask for older ones;
  they're sent over the network for the page, and the buttons in between don't keep them.

### Open questions

1. **Event identity.** Proposed: time at 1 ms, unique per origin (a second event in the same ms is moved 1 ms
   later), with no sequence number. 24 bits of ms (a 4.66 h window) is 3 bytes, the same as a 0.1 s u16 and a u8
   sequence, and the time doubles as the order for catch-up ("I have origin X up to T").
2. **Not sending the same thing twice.** Each change would go out as an event (7–11 bytes) and as a hot item
   (25 bytes plus 8 of item header). Hot items could go on carrying the live display (hold progress, clocks) only
   every 10 s, with changes as events. That touches how buttons see their neighbours in a line (owner and
   `owned_since` come from the hot items now).
3. **Clocks and network time.** The game clocks count this button's own ms; network time also jumps forward when
   it syncs. Rebuilt from network times, a jump inside a running span would count as time run. Either the clocks
   count network ms (a button joining a network that's ahead loses the gap from its countdown), or they stay as
   they are and every jump over some size is logged, for the page to take out. The drift corrections otherwise
   come to tens of ms an hour, and each snapshot puts the clocks right.
4. **Time after a power-on.** Network time starts from 0 after a power-on, which would put that button's events
   before its older ones. The ring could start it from just after its last logged event instead (forward-only
   kept; the time it was unpowered is lost until it hears a button further ahead).

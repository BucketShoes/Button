# Everything as events: the next stage

Design, 2026-12-05; built the same day (steps 1 to 4 of the order of work; step 5 is for later). It follows the
timeline (`design/lines-timeline.md`, "Timeline"), which already logged every button's events and passed them on
in order. This stage makes that the only way state moves: the latest-wins streams, the commands and the summaries
are gone. "As built" at the end has the values and the choices made while building it.

## Why

- **Bugs from latest-wins state:** removing a line often leaves one or two buttons stuck in it; a rewind sometimes
  leaves one button wrong; resets with buttons in different modes (some in a line, some invulnerable, some two
  timers) held together don't form one line. All of them come from state that's sent as "the latest" and can be
  skipped or overtaken, or from commands that are dropped (below), instead of a sequence accepted late.
- **Duplication:** each change goes out as a hot item and as an event, and the hot item is sent again every 10 s
  even when nothing changed. A new version costs the same airtime as a change, and makes every digest disagree
  until it has spread, which sets off summaries (a large share of the radio time in the radio stats).
- The event log was always meant to be how state moves. Like a database: occasional full copies (snapshots) and
  the log of what happened since (events), shipped in order.

## Agreed

- **Everything a button says about itself is an event,** logged by every button and passed on in order per origin:
  game state, holds, status changes, settings, line membership, and what admins tell it to do.
- **Snapshots** stay as now: the occasional full state (at a start, a reset, a settings or line change, a rewind,
  every 30 min of activity), so a reader can start from one.
- **Accepted late:** an event changes things whenever it arrives, in its origin's order (order across origins can't
  be relied on). (As first built there were no deadlines, playing a sound included, except identifying one button; from 2026-12-31 they
  all have one, below.) A button that flashes
  several seconds after it was asked for can be taken for the wrong one, so that has the shortest, a few seconds.
  Identify all is a check of how well the clocks agree: late, it flashes out of step, which shows that.
- **Durations are measured on the button's own clock.** Network time only places events in the timeline; it can
  jump (an off button joins with a later time, or the slow crystals catch up), so nothing a button times uses it.
  A hold that started 3 s ago by its own clock is 3 s old whatever the network time did. (Line lockouts already
  work this way.)
- **No hot items.** Owner, running, the clocks and how long it has been owned by its owner (line lockouts) are all in the
  snapshots and events already; the timeline page draws them from there.
- **No 10 s resend.** A neighbour is known alive from its link heartbeat; a button further away from being in a
  neighbour's neighbour list.

## The streams

| Now | Becomes |
|---|---|
| hot (latest-wins, on change and every 10 s) | removed: snapshots and events, plus the hold-stage events below |
| status (latest-wins, every 30 s) | events on change only: battery (at most once a minute, when the percent moved or the level crossed low), USB, dimmed or auto-off, phone count, neighbour list. Uptime is dropped (the heartbeat shows the button is up). The music clip is just a sound |
| config (latest-wins, settings plus line) | a settings event: the whole config and the line, on change. So the log knows past settings and line membership, and a rewind can go across them |
| commands (in order, but expiring after 10 s, and dropped in bursts) | admin actions as events from the admin's origin (below) |
| events (stream 4) | the one stream |
| heartbeat, 1 s per link | stays: network time; its digest becomes a slow check (below) |
| summary and event summary | only when a link comes up (below) |

## Passing events on

- **Every event crosses every link once.** Per link and per origin, each side knows the newest it has sent the other
  and the newest it got from it; anything newer it has, it sends, oldest first. If both send the same one at once
  (a race), the receiver drops the copy: at most one duplicate per link.
- **In order per origin per link,** always: a link is reliable and in order while it's up, and a sender never
  sends an origin's event unless the receiver has the one before it (or it's a snapshot).
- **When a link comes up,** each side lists "I have origin A up to time T" for every origin it has (6 B each), once,
  and from then on the link runs as above. Nobody tells anyone what a third button has, so there's no cost per
  pair of other buttons.
- **The heartbeat digest** becomes a hash of that list, checked slowly: if it still disagrees after about 30 s,
  exchange the list again. That's a safety net, not part of the normal flow.
- **Catch-up after a long time away:** a sender starts each origin where the receiver's copy ends, or, when that's
  gone from its own log, at the oldest snapshot it has, and presents it as one consistent timeline from there.
- **Holes** (found and fixed 2026-12-29). Nothing compared more than each origin's newest event, so a hole behind it was
  invisible to everyone, and stayed. They came from: events after a snapshot skipped when they'd have been in the same
  frame as it; a catch-up starting at one of the few snapshots remembered in RAM (or 64 KB back) when the receiver's
  copy ended further back; frames lost to a full receive queue. Now the first of each origin's events in a frame has
  the time of the one before it in the sender's log in front (stream 5): a receiver without that one takes none of
  them and sends its summary again, and the sender goes back. When the sender hasn't got the ones between either
  (stream 6), they're taken, with the hole. Holes from before stay: a receiver never goes back behind its newest.
- **Later, maybe, to save airtime** (probably not needed below 10 or so buttons; the events are small): don't pass
  Bob's events to Charlie when Charlie has a working direct link to Bob (from the neighbour-list events). Then a
  button that loses its direct link to Bob tells its other links "I have Bob up to T", so whoever held back resumes
  from there. Not in the first version.

## Holds

- **Events:** press (the team it's for, and flags such as denied by a line or game paused), each stage reached while
  still held (the capture point, pause, reset, power-off), and the **result**: what the hold did (nothing, a
  capture, a pause, a reset, power off; later others, such as factory defaults), with the time held by the
  button's own clock and the stage it reached. A later stage replaces an earlier one; the result confirms.
- **The result, not just a duration:** what a hold does won't always be a matter of time (in a "hold two at once"
  mode a reset might be taps), so the button says what it decided. The time held is still kept for the admins: a
  19 s hold on a 20 s capture is a near miss worth seeing.
- **Nothing is final until the result.** The button still plays everything as it goes (the capture call at the
  capture point), and the page shows it the same way, marked as not yet confirmed. Let go at the capture stage: a
  capture. Let go in the pause stage: a pause, undone back to the time and team before the hold (as now). Let go in
  the reset stage: a reset. Held on to power-off: the result ("power off") is logged and given a moment to go out
  before it switches off (as the network already gets a moment to hear it's off); the game was never paused or
  reset, so it is still ticking (on the LP timer) when it comes back on, on the team it had.
- **A button that dies while held:** its next start shows the hold never finished, so the hold counts as abandoned.
- (Not network: a tap let go before its sound starts should still make a short sound, so taps can be counted. A
  separate fix.)

## Lines

- **Membership is a list of node ids, in order,** not an index and a count. Each button finds its neighbours in
  the list. Shown the same way ("3rd"); a button joining late or leaving is an edit of the list.
- **Forming by holding:** every button works out the same answer from the same hold events, so no button is in
  charge and none has to be reachable:
  - presses that started close together (each within 1.25 s of the one before, by their timeline times) are a
    group (a chain, so every member works out the same groups);
  - any member whose latest hold event is a press or a stage is counted in (still held);
  - one whose result is a reset is confirmed; any other result (let go earlier, held on to power-off) drops it out;
  - the line is the group in node-id order.
- **Until it's confirmed:** a late event ("I let go at 4 s: a capture, not a reset") changes the group whenever it
  arrives, and every member works out the same new line. It's cheap to count every held button in and take it out
  if it wasn't.
- **Separate lines:** groups whose presses weren't close together are separate lines, as now; a new line's number
  still avoids the numbers in use.
- **The line's id stays put once formed** (its number and colour come from it, and people have seen them):
  - at its reset, each member logs a line event: the id (from the group it saw, as now) and the members in order;
  - if two members saw different groups (an event arrived late), their proposals disagree; every button applies
    the same rule to pick one, the earliest proposal (then the lower id), and the others take it, so they end up
    on one line. ("More members wins" was the first idea, but a member heard of late proposes the whole group,
    itself included, so its proposal would always have the most and change the id.)
  - a member found later (its press was in the group but heard late) joins the line that's already there, without
    changing its id;
  - **confirmed:** at the end of its "LinE" display (15 s after it let go), the button whose proposal won logs the
    line as it has it, latecomers included, as final. Every member takes that list as it is whenever it arrives, so
    they all end up on exactly the same line, whatever order they heard things in (latecomers' order included).
    After that, a late press doesn't join by itself: adding it is the admin's Lines. If the confirm never comes
    (the proposer went out of range), each member stops forming 30 s after its own reset and keeps its own view; a
    confirm that arrives later still sets the line, unless an admin has set it since. (Stopping each one at its own
    next press, as first built, didn't line up in time at all: one member could take a latecomer another had
    stopped listening for.)
- **Order** at forming: by node id. A member found later goes on the end, so no one already placed on
  the field by the number they showed has to move (slotting it in by node id would renumber the others). It gets
  the same line colour, so it looks like a founder; the "LinE" sweep down the line on each button may cycle only
  the founders on some, which is fine.
- **The same machinery later for "hold two buttons together to capture":** the capture sounds less final until
  the other button's press is seen, and the result is confirmed from the events.

## Admin actions

- **An admin action is an event from the page's origin:** what it does and which buttons it's for. It's logged and
  passed on like any other event, and a button acts on the ones for it, in order, whenever they arrive. None has a
  deadline except identifying one button (see *Agreed*).
- **The button's own event** records the result (as now: "owner set by admin X"), so the timeline shows what the
  admin did and what each button then did.
- **A rewind is an action per button,** sent together (the pause, the lines as they were, the mode, then each
  button's state). One action with every button's state in it doesn't fit an event (100 bytes at most, a Coded
  frame), and it doesn't need to: as events, none of them can be dropped.

## Page

- Reads all state from the events: the overview, the cards and the lines come from the same replay as the
  timeline. No hot items.
- Shows a hold's stages as it goes, marked unconfirmed until its result.
- Sends admin actions as events. Shows an action as "sending…" in the event list until it's back from the network
  (in the network, so it reaches every button); the button's own events then show what it did.

## Order of work

1. Admin actions as events. This is the likely fix for lines that won't clear and one-button rewinds.
2. Status and settings as events; the page reads everything from events; remove the hot stream, and the hot,
   status and config parts of the digest and the summary.
3. Holds confirmed by their result event, with the stage events.
4. Line membership as a list; forming from press times.
5. Later: holding back events a neighbour gets directly.

## As built

- **Protocol:** frame version 2, protocol version 4; page and firmware change together. Frames: hello, items (events
  only), heartbeat, event summary, log request (`design/ble-protocol.md`, "Network"). An event is at most 100
  bytes of data (`TLOG_PL_MAX`), which a Coded frame fits.
- **Links:** each side lists what it has when a link comes up; the heartbeat carries a hash of the list, and the
  lists are exchanged again only after 30 s of disagreement. The old relay rule is gone: every event goes over every
  link.
- **A page's events** enter at the active link, joined on to the newest of them that node has sent back, so a button takes
  them only in order; the page sends the rest again every 2 s until they come back too (below). Its origin id and its own
  events are kept across reloads; the first, and one every half hour, is a snapshot (cause 7), so any button can place them.
- **Deadlines** (from 2026-12-31; none before, but identifying one button): an action that arrives later than this isn't
  carried out. 2 min for what takes a button out of the game or is only for the moment (Power off, Shipping, Mesh off,
  Reboot, Defaults, erasing the scan log, sounds, identify, battery); 30 min for the rest (owners, clocks, pauses,
  settings, lines, places); 3 s for identifying one button. The button checks, so it's the same for one that comes from
  another button and one the page sends again. An action from before a button's current start (less a
  minute, moved on with its network time jumps) is history and isn't carried out: a button that joins mid-game
  doesn't replay the evening's actions, while one that was out of range (still running) or restarted gets what it
  missed.
- **Status:** logged when the flags (USB, dimmed, half the LEDs, low battery) or the phone count change;
  the battery when it has moved 2 % (at most once a minute); the chip temperature when it has moved 5 °C (at most
  every 3 min), and in every status logged anyway. Uptime, the restart counts and the deep-sleep wake
  details went: the start event has the restart reason and count, and the wake log (characteristic 7) the wakes.
- **Connections** (from 2026-12-31 an event of their own; before, in the status): logged when a link comes or goes.
- **Snapshots** are followed by the settings, the line, the status, the connections and the place, so a reader starting at
  one has everything. When one of those is what makes a 30 min snapshot due, it's only in the snapshot. A reset is a
  small event of its own (from 2026-12-31; before, a snapshot).
- **Holds:** the game state of a hold is logged at its result (the snapshot it would have written waits too); the
  capture event says how long ago it was taken, so the line lockouts still count from the capture point. A hold that
  ended some other way (it went off) gets its result logged then.
- **Forming:** each button keeps, per other button, the hold its forming is about: its latest press from before this
  button let go, so presses in the game afterwards (captures) don't take a member out. Presses more than 90 s from
  this button's aren't looked at. Forming closes at the winning proposer's confirm (15 s after it let go), or 30 s
  after this button's own reset without one, at its next reset, or at an admin's line.
  Owners by side of the line are set while nothing has happened since the reset; later changes keep owners.
- **The others' state in the firmware** (for the line rules and forming): from their events as they arrive, and
  read back from the log (from each origin's latest snapshot) when the radio starts.
- **Page:** every card, the lines and the timeline come from replaying the events. A button is live when it's
  reachable: linked to this page, or in a reachable button's latest list of links. Others are shown only if they
  logged something in the last 2 hours (the log can hold last week's buttons). Rewind can now cross line changes:
  the lines go back to as they were.
- **Not done:** holding back events a neighbour gets directly (step 5, maybe from 10 or so buttons); the page
  doesn't show per button whether an action has been carried out, only that it's in the network.

## A page's commands when the nodes aren't linked

A page's events go through its active link only. On becoming the active one, a node sends back the ones of this page's it
has, as the page's list says nothing of them. From there the page sends it all the later ones, in order (`admin.rest`). So a
node that missed some, being off or out of the others' reach, gets those before the next, and nothing is cut off: a node
never takes an event from before its newest. A node that has none is given time to say so, then gets them from the snapshot
before the first that's not in yet.

Until 2026-12-31 the page joined them on to the newest that had come back from any node, and one without that refused all
that followed: Shipping, pressed for four nodes that were off, reached none (2026-12-30: the Power off before it had only
gone to one of them). Nodes the active one has no path to still get a command only once they're the active one themselves,
or meet a node that has it. A command missed long ago is carried out then, as when it comes from another node, unless the
node has started since.

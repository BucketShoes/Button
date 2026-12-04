# Everything as events: the next stage

Design, 2026-12-05. Not built yet. It follows the timeline (`design/lines-timeline.md`, "Timeline"), which already
logs every button's events and passes them on in order. This stage makes that the only way state moves: the
latest-wins streams and most of the summaries go. The section at the end, "Implementation notes", is for building
it and is to be removed once it's built.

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
  be relied on). No deadlines, playing a sound included, except identifying one button: a button that flashes
  several seconds after it was asked for can be taken for the wrong one, so that has a deadline of a few seconds.
  Identify all is a check of how well the clocks agree: late, it flashes out of step, which shows that.
- **Durations are measured on the button's own clock.** Network time only places events in the timeline; it can
  jump (an off button joins with a later time, or the slow crystals catch up), so nothing a button times uses it.
  A hold that started 3 s ago by its own clock is 3 s old whatever the network time did. (Line lockouts already
  work this way.)
- **No hot items.** Owner, running, the clocks and how long the owner has held it (line lockouts) are all in the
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
- **Catch-up after a long time away:** a sender starts each origin at a snapshot when the gap is too big (the 64 KB
  cap now), and presents it as one consistent timeline from there.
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
  - presses that started close together (within 1.25 s, by their timeline times) are a group;
  - any member whose latest hold event is a press or a stage is counted in (still held);
  - one whose result is a reset is confirmed; any other result (let go earlier, held on to power-off) drops it out;
  - the line is the group in node-id order.
- **No deadline:** a late event ("I let go at 4 s: a capture, not a reset") changes the group whenever it arrives,
  and every member works out the same new line. It's cheap to count every held button in and take it out if it
  wasn't.
- **Separate lines:** groups whose presses weren't close together are separate lines, as now; a new line's number
  still avoids the numbers in use.
- **The line's id stays put once formed** (its number and colour come from it, and people have seen them):
  - at its reset, each member logs a line event: the id (from the group it saw, as now) and the members in order;
  - if two members saw different groups (an event arrived late), their line events disagree; every button applies
    the same rule to pick one (proposed: more members wins, then the lower id), and the others take it, so they
    end up on one line;
  - a member found later (its press was in the group but heard late) joins the line that's already there, without
    changing its id.
- **Order** at forming: by node id, as now. **Proposed:** a member found later goes on the end, so no one already
  placed on the field by the number they showed has to move. (Slotting it in by node id would renumber the
  others.)
- **The same machinery later for "hold two buttons together to capture":** the capture sounds less final until
  the other button's press is seen, and the result is confirmed from the events.

## Admin actions

- **An admin action is an event from the page's origin:** what it does and which buttons it's for. It's logged and
  passed on like any other event, and a button acts on the ones for it, in order, whenever they arrive. None has a
  deadline except identifying one button (see *Agreed*).
- **The button's own event** records the result (as now: "owner set by admin X"), so the timeline shows what the
  admin did and what each button then did.
- **A rewind is one action** with every button's state in it, not one command per button.

## Page

- Reads all state from the events: the overview, the cards and the lines come from the same replay as the
  timeline. No hot items.
- Shows a hold's stages as it goes, marked unconfirmed until its result.
- Sends admin actions as events. Shows an action as pending until the button it's for has logged doing it.

## Order of work

1. Admin actions as events. This is the likely fix for lines that won't clear and one-button rewinds.
2. Status and settings as events; the page reads everything from events; remove the hot stream, and the hot,
   status and config parts of the digest and the summary.
3. Holds confirmed by their result event, with the stage events.
4. Line membership as a list; forming from press times.
5. Later: holding back events a neighbour gets directly.

## Implementation notes (remove once built)

- **Why commands drop now** (`src/mesh.c`): they expire 10 s after the page sends them (`CMD_TTL`, page); a button
  holds at most 4 waiting for a missing earlier one (`PEND_N`), keeps 8 per admin to pass on (`LOG_N`), and acts on
  8 per pass (`EXEC_N`); a missing one is skipped after 10 s (`GAP_SKIP_MS`); and a new link assumes the other side
  already has every command (`link_get` sets `cmd_sent` to `cmd_h`). A rewind is 1 + N commands (1 + 2N with mode
  changes); saving a line is one per member. Trying again too soon can leave one button with a wrong state until it
  reconnects.
- **Why forming fails now** (`holders_watch`, `holders`, `line_form` in `src/main.c`): it reads other buttons'
  holds from their hot items (latest-wins), and needs each one's reset stage to be seen within 10 s of this one's,
  1.5 s after this one's reset (`FORM_WAIT_MS`). The reset comes at the hold time + 9 s, plus the capture call
  (`s_hold_shift`) only if the press captured, so buttons with different hold times, or a denied press in a line,
  reach it seconds apart.
- **Where hot is read now:** in the firmware, the line rules (`line_node`: a neighbour's owner and
  `owned_since`) and forming (`holders_watch`); in the page, `Btn.onItem` (stream 0) for the overview and cards,
  and `lines` for owners. The demo makes hot items too (`docs/demo.js`).
- **Sizes:** `TLOG_PL_MAX` is 24 B and `ITEM_MAX` 64 B; a settings event (46 B of config, the line, up to 24 members)
  needs about 110 B. Coded frames are 120 B at most (`FRAME_MAX_CODED`), less 6 B of frame header and 8 B of item
  header: so either a member list split over two events, or a cap on the members in one event. The record length
  byte allows up to 255 B.
- **Event types now** (`src/main.c`, "timeline"; table in `design/ble-protocol.md`): 0 snapshot, 1 capture, 2
  owner set, 3 clock set, 4 run, 5 game pause, 6 win, 7 press, 8 release (already the held ms and stage), 9 power,
  10 boot, 11 time jumped. New: stage reached, status, settings, line, admin action.
- **What the link tracking already does:** each link's cursor (`ev_link_t` in `src/mesh.c`) already keeps, per
  origin, the newest the other side has (from what was sent or received), and only sends in sequence. Removing the
  relay rule for events is removing the `has_fresh_link` skip in `ev_fill` and the cursor going back on a summary.
- **Protocol:** page and firmware change together; bump `PROTO_VERSION` and the frame version.
- **Line id now:** `line_id_of` in `src/main.c` is a CRC of the members' ids, and the number and colour are the id
  mod 6; forming steps the id past numbers in use (`line_form`).
- **Power off now:** `mesh_set_off` drops button links `OFF_DROP_MS` (3 s) after going off, so the result event has
  time to go out if it's logged before `power_set(PWR_OFF)`.
- **Still to decide while building:** the exact group rule for forming (within 1.25 s of the earliest press, or of
  any member); the merge rule for disagreeing line events, and whether late members go on the end; the battery
  step; the identify-one deadline; whether a direct write to the old command characteristic stays (pages from
  before this stage).

# Mechanics: what nodes can do in a game

Collected 2026-12-21 from discussions with the user since 2026-11-18. It maps game mechanics to what nodes can
measure, decide and show. Nothing here is built unless it says so, and nothing is decided unless it says so. The
built mechanics are in `design/user-guide.md` and `design/lines-timeline.md`; positions in `design/map.md`; devices
heard in `design/trackers.md`.

**Words:** *press* is a player pressing the lid; *own* is a team having the node (its colour). "Hold" is avoided
here: you hold (press) it until you hold (own) it, and context often doesn't say which. The page's "hold time"
setting is called the press time here. Some mechanics exist in both meanings (points while pressed, points while
owned), as different modes.

## Principles

- **A sliding scale.** At the basic end nothing changes from medieval to techno: the buttons replace scrunchies on
  a pole (hard to see from a distance) with lights, and the chess clock (flipped instantly, so two players at a
  point flip-flop it while the time runs out) with a press that takes long enough to leave the attacker
  vulnerable. Beyond that, nodes mostly make scorekeeping easier, and only some game modes add mechanics the
  nodes enforce.
- **The page is optional** for the basic modes (owner, timers, lines), reachable from the buttons alone. Advanced
  mechanics can be page-only, since a GM chooses them before the game.
- **Degrade gracefully.** A mechanic built on an unreliable measurement must only degrade when it's wrong:
  - allow it anyway, and tell players not to (a red light: "someone is close, don't capture; go ahead if it's
    just broken");
  - slow it down (a 3 s press when nobody is near, 10 s when an enemy is: if nobody stops you in 10 s, there
    probably wasn't one);
  - only tell the admins, who can ignore it;
  - only log it, for review after the game (shadow mode).
- **Blocking is the worst way to be wrong.** A "no, you can't capture now" stops players trying, so nobody tries
  to stop them either, and after the game there's no way to tell what would have happened, or to fix it. A wrong
  allow can be reviewed and corrected afterwards; a wrong block can't. Hard blocks come only from exact inputs
  (presses, ownership), and the page can always override.
- **Replay matters as much as the moment.** During a game everyone is too busy; afterwards the GMs review it and
  decide how its events affect the story. Most mechanics are worth recording even where they change nothing in
  play. Some direct feedback helps too (a chest's position along its path, on a screen).
- **GMs run games differently.** Some want it fully automated (press start: the nodes announce the whistles,
  run the tug of war and the king of the hill, count the resources); others only want a better scrunchie.

## Judges

Where the logic runs. A mechanic is: measure, judge, announce, react, and these needn't all be on one node.

- **A judge** watches inputs, decides, and announces an event; every node reacts to the event (a line advances,
  a gate opens, a sound plays).
- **Any node with network time can judge,** and so can a page (a browser with a time). The whistle's judge can
  be a page or any node.
- **Judging on collective information:** the bomb at the gate can be judged by the bomb, the gate, any other node
  or a phone. Even "how far is A from B" is collective: A's range to B and B's range to A both count, and every
  fixed node can add an opinion. One node announces the result, so there's one answer; the others have the same
  inputs and can check it.

## What nodes can sense

| Input | Where from | How good | Status |
|---|---|---|---|
| Presses | the lid, pedals, an external arcade button | exact | lid built; pedals wired, unused |
| Who owns each node | every node knows every node's state | exact (stale only when out of touch) | built |
| Network time | forward-only ms counter shared by the network | good to a connection interval per hop; ping sync later | built |
| FTM ranges between ESPs | slots on network time, every pair both ways | to a few metres, out to 160 m and more | built |
| BLE RSSI of tags and phones | scanning on every node, reports to all | near or far at best: one strong reading reliably means close, a weak one proves nothing | built (scan, report, log) |
| GPS | a node with a receiver (the XIAO's hardware record has a GPS pin) | metres, in its own frame | pin recorded; NMEA not read |
| Props | a pot or contacts (a flag up or down, a quest item inserted) | exact | idea (pedal pins are ADC-capable) |
| Sound | a node with a microphone hearing a ref's whistle | likely good for a loud whistle near it | idea; b43 has no microphone |

A boss or a flag carrying an ESP is FTM, not a person's location: rules can use where the necromancer is as
reliably as where a chest is.

**Frames:** proximity (near or far from a node), position from distances to nodes (FTM or RSSI), and position
from GPS. GPS and node distances disagree with each other when nodes are placed wrongly, but each mostly agrees
within itself. The map works in metres north and east of an origin kept only on each phone (a game field's point,
or a 0.002° grid point, so logs don't hold a home address); GPS has to be converted into that frame, not kept as
latitude and longitude.

## What nodes can show

The ring, the team LEDs and an external string on the pole (owner, or a cue such as red for contested); the two
displays (clocks, numbers such as a distance or a score); the speaker (15 mm on b43: heard near the node, not
across the field); a status LED on boards that have only that; events on the timeline and the map for the page;
servos (an idea: a flag that raises itself for the owner).

## Existing mechanics, and what the map adds

| Mechanic (built) | Players | How it was done | Map, ranging and whistle could add |
|---|---|---|---|
| Owner (teams only) | See who owns it from across the field | Scrunchies, flags | The owner on the map and in the replay |
| Capture by press (3 s by default) | Must commit, vulnerable while pressing | Chess clock flipped instantly | Slower when an enemy is near (below) |
| One timer, two timers (count down or up) | King of the hill, breaking down a wall | Chess clock | — |
| Lines: tug of war, forge-a-path | Only the front can move | Ref judges the circle at the whistle | Lock-in at the whistle; uncontested lock-in |
| Timeline, round summary, rewind | — | GMs counting by hand, if at all | Where the flag, bomb and chest were, in the replay |

### Lines: lock-in and the whistle

The ref's rule is that a point moves on when it was owned uncontested (nobody in the circle) at the whistle. The
buttons avoid needing the whistle by changing the rule: the next button opens a set time (the advance time) after
a capture. That's impractical for GMs by hand but easy for buttons. It changes the game, though: players respawn
at the whistle, so capturing one point and attacking the next without a respawn in between can be more lopsided
than counting the capture as the players are released to defend the next one. With a whistle judge (below), "the
next one opens at the whistle" becomes possible. Uncontested could be judged by nearby enemies, degraded as a
slower capture rather than a block. Some games always let a line move on, with no contest check.

### Lines: two fronts at once

Two buttons in a line can be captured at the same moment, leaving a broken line with more than one front. In
practice it usually sorts itself out and the buttons allow it now. The user's idea: during the press, the two
come to an agreement. B, starting later, gets a slightly longer build-up while it hears whether A captured or let
go: A let go, B plays success; A captured, B plays fail. If B hears nothing by about 4 s, it captures anyway and
the line may break. Once the success sound has played there's no going back. The build-up sounds can already be
timed to fit. (`design/plans.md` has a related item: a setting to allow or forbid paradoxes, forbidden by
default.)

## The whistle

Respawns, spell and ability refresh, and a ref's line advances happen at the whistle. Only mechanics that use it
need it: others run on their own timers.

- **Regular:** a period (90 s, 2 min, 3 min), on network time, with page buttons to bring the next one sooner,
  push it later, or call it now (GMs balance games this way, such as letting the losing team spawn early).
- **Manual:** a long or unlimited period, and "now" pressed each time.
- **The judge:** the page, or any node. A GM who keeps consistent timing now stares at a phone stopwatch the whole
  game; the network can take that over.
- **Announcing it:** if the nodes run it, players must hear it: at the respawns, and across the field so everyone
  knows they're coming. Small speakers are hard to make that loud; a ref with a whistle is turning a person into a
  speaker. Or only the admins are told ahead (the page dings about 5 s before) and a ref blows the whistle on cue.
- **The ref's whistle as the trigger:** a node with a microphone hears the whistle and announces it on network
  time, so manual whistles drive the nodes too.
- **Reaching the admin:** the problem is a phone in a pocket. Options: the page with its screen on and a lock
  against pocket presses; a push notification from a server (one phone with internet anywhere); a tag or small
  device in the pocket that a node rings. The user wants to avoid an ESP in everyone's pocket.

## The likely first mechanics

The ones easily explained to players and either reliable or degrading well, or the ones most impractical without
nodes.

### Simultaneous press

- **Players:** press several buttons at once, for a set time, to capture one objective.
  - Close together (3 buttons 2.5 m apart, out of one person's reach): it takes a group, a show of strength,
    perhaps under a rain of arrows. All N buttons go towards one objective and announce together that the gate
    has been destroyed.
  - Far apart (points 50 m apart): separate groups must coordinate the timing, maybe with a diversion. Three is
    probably too hard (one defender at one point stops it); two, with other objectives as a diversion, might work;
    three could still break down part of a wall.
- **Now:** a ref counts heads, or it can't be done (nobody can judge two places at once).
- **Nodes:** the same mechanism as forming a line (each sees the others' presses; starts within a window count as
  together), with a required overlap time. Presses and network time are exact, so it can be enforced.
- **Variants:** pressed together, or owned together (two points owned by one team at the same moment, or at the
  whistle).
- **Judge:** any of the buttons, or the objective's own node; all of them announce.

### Points by position

- **Players:** move a thing (a heavy chest two people carry, pushed back and forth by both teams) and score by
  where it is.
- **Now:** a marshal estimates the position at the end or at the whistle, and tells players who stray to go back
  to the rope.
- **Three kinds of position:**
  - **Between two nodes:** from the ranges to a node at each end (a straight line).
  - **Proximity:** near to or far from one node, in distance bands.
  - **Along a path:** the rope laid round the field, not a straight line. The rope is the real path; the nodes'
    idea of it is a guess.
- **Tracing a path:** before the game, carry a node along the rope, ranging continuously, or walk it with GPS, or
  both. During the game the position is its projection onto the traced path. There are two errors: where the path
  is believed to be, and where the node is measured now. Cones and obstacles usually keep players on the path, so
  shortcuts matter little. The distance off the path could warn players or admins ("go back to the rope"); which
  way "back" is depends on which team is pushing, but telling players to go back and then allowing movement from
  anywhere on the path may be enough.
- **Nodes:** a node in the chest, or the nodes at the ends, ranging it. Points per second, per whistle, or at the
  end. Feedback: the chest's position on a screen, or each end node showing its team's score.
- **Ranging:** the moving node needs far more FTM sessions than the fixed ones (below).

### Slower capture when enemies are near

- **Players:** a red light means an enemy is close. Capturing takes longer (10 s instead of 3 s), or is still
  allowed but players are told not to while it's red.
- **Now:** "nobody inside the circle", judged by a ref or not at all.
- **Nodes:** tags or phones heard loud nearby; teams from which respawn a device was seen at. The circle becomes
  "close enough to turn the light red", so the mechanic follows the measurement and players adjust to it.
- **Degrades:** RSSI misreads cost seconds, never the objective. A boss or flag carrying an ESP can use FTM
  instead. Contested times are logged for the review either way.

### Resource counting

- **Players:** gather resources (sacks, barrels, chests) and bank them at a collection point.
- **Now:** the GM counts what's in the circle at the end of the game, or at the whistle.
- **Nodes:** tags on the resources, counted near a node at the collection point (any node: a button, a XIAO;
  nobody need notice it). Live, per whistle, or at the end. Missed tags affect both teams alike, so it's fair for
  a score. A big chest might be a full node with FTM instead, if it's the main objective.

### Escort the flag

- **Players:** carry a thing somewhere: a flag returned to base (CTF), laps round the field, a bomb to the gate.
- **Now:** a marshal tallies returns or walks with the bomb and declares it.
- **Nodes:** an ESP on the flag or bomb, ranged by the fixed nodes. Returns and laps counted from its distance to
  base or to waypoints; "the bomb has exploded at the gate" judged from the ranges (by the bomb, the gate, or any
  node), and announced.
- **Ranging:** a mobile node could stay a responder all the time while the others take turns to range it, instead
  of every node ranging every other in each window.

### Announcing the whistle on a regular timer

As above: a period, with page buttons for sooner, later and now; the nodes play it, or the admins are told ahead.

## Further mechanics, for context

| Mechanic | Players | How it's done now | Nodes | Reliability |
|---|---|---|---|---|
| Requires and lockouts | Objectives in an order, possibly asymmetric: supplies before the battering ram before the gate before the shrine; the other team takes the supplies and the army falls back; the blacksmith repairs the gate while the shrine stays destroyed | GM's narrative rule, enforced by a marshal | A rule on other nodes' owners (lines are the strict straight case of this) | Ownership is exact |
| Lockout by proximity | No capturing the shrine while anyone is at the well; too many poison capsules near the well poison it; no opening the gate while the minotaur is near | Ref's judgement | FTM to an ESP the boss carries; tag counts | FTM good; RSSI only to degrade (slow, warn, log) |
| Repeated presses | Crew a catapult: load and fire it again and again; the gate falls after enough shots | Ref counts shots | A button on the prop counts presses; the gate judges | Exact |
| Props | A flag raised or lowered; a quest item inserted; a flag that turns itself for the owner | Players move it, honour system | A pot or contacts as an input; a servo as an output | Exact |
| First capture by who's near | An uncaptured point goes to the team of whoever is nearby | Random or tap count now | Tags and teams by respawn | Degrades: a press can still choose |
| Enough nearby | A point can be taken only with enough resources, flags or trackers near it, or becomes owned at a threshold | — | Tag counts | Degrade, or log |
| Zombies, infection | Spreads player to player | Players and refs | Nodes can't sense player to player; they could be cure stations or sources ("near the well") | People mechanic; log sightings |
| Generic trigger | `if <node X> [not] within <d m> of <node Y> for <t s> then <node Z> <can't be captured / becomes captured>` | — | The general form of most rows above | Depends on the input; the user isn't sure it makes fun games |

## Measuring well enough

- **Seeing the quality:** an easy view of how well things are measured, such as a distance to a chosen node on its
  screen (or the page), with its spread.
- **How hard to range:** settings for how aggressively to do FTM against BLE scanning, per node: fixed nodes
  rarely once placed, a chest or bomb in play continuously, tags and phones by BLE only.

## Setting up mechanics in the page (a suggestion, not decided)

A few named mechanics, each with its own simple form, rather than a scripting engine with a bad UI. Underneath
they could share one record (condition, effect, target) that every node evaluates the same way, so a later
"custom" form needs no new firmware. Each could run log-only first, so a new mechanic earns trust before it
changes play.

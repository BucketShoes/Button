# Plans and ideas

This is a running log of what's planned, what's an idea, and what we've decided. Newest decisions go at the
top of their section. The detailed designs are in `design/`: `ble-network.md`, `lines-timeline.md`,
`power-lifecycle.md`, `audio.md` and `wifi.md`.

## Done

- **Lines (tug-of-war, forge-a-path):** a team can take a button only next to one it owns or at its end, with
  retake and advance times on the network clock; formed from the page or by holding several buttons to the reset.
  Built, works in the page's demo, not yet tested on buttons. See `design/lines-timeline.md`.
- **Network time:** 64-bit, forward-only, carried across deep sleep and every reset but a power-on by the LP timer.
  "Identify all" starts at network time + 1 s, so how together they flash shows how well the clocks agree.
- **Button-to-button network over BLE** (stages 1–4 of `design/ble-network.md`): Coded PHY (S=8) links between
  buttons and to phones, with legacy adverts kept for Chrome; network time; hot, slow and config streams with
  suppression and summaries; commands from any admin, delivered in order exactly once, with expiry and page
  failover. Stage 1 is tested on hardware (a phone on Coded); stages 2–4 build and work in the demo, not yet
  tested on buttons. It replaced the advert-only mesh first planned here, and 802.15.4 wasn't needed.
- **Sounds:** an FM synth with a medieval set (the default) and a sci-fi set; a PC renderer
  (`tools/render_sounds.c`) to listen to them. See `design/audio.md`.
- **Power lifecycle** (see `design/power-lifecycle.md` and the README "Power" section):
  - states: on, auto-off (dark, still in the game and network), peek, off (legacy adverts every 2–2.5 s, phones
    only), and deep sleeps for shipping, low, dead and overdischarge; the game state kept across all of them;
  - battery levels from an open-circuit-voltage estimate (not instantaneous readings): low < 3.5 V, dead
    < 3.3 V, overdischarge cut-out < 3.1 V (not 3.0 V as first planned);
  - off for 8 days goes to the low sleep (a press peeks), in place of "a week idle below 3.5 V";
  - the brown-out detector stays at the IDF default (2.51 V), not SEL_3: a high level only turns load dips into
    reboot loops, and the firmware does the cut-out;
  - BOOT: hold 3 s to power off, 8 s for default settings;
  - a wake log and wake counts in the page's Advanced.
- **Page:** the overview shows every button's battery (the "battery list" idea), the game bar plays a sound
  (the whistle by default) on every button, game pause and resume, phones connected per button.
- **Stage 1, BLE control page:**
  - modes (teams only / one timer / two timers), count up or down, hidden numbers;
  - hold time, colours, start team, and tap-to-pick-team;
  - identify, battery, set owner, lock, sounds, live time adjust;
  - wall clock, and all-buttons commands (resume, pause, identify, sound, power off, copy settings).
- **Volume and LED brightness settings,** because full volume browns out on USB-only power (volume now defaults
  to 80 %, LEDs to 50 %).
- **Reboot counter and last reset reason** in the page, so brown-outs show up.
- **Power modes (on / peek / off), first version:** light sleep when idle, amp and PDM off between sounds, idle
  dim, auto off, slow BLE while off, hourly battery checks, and low-battery deep sleep levels.

## Next stages

1. **Test on buttons:** network stages 2–4 (button links, streams, commands and failover) and lines.
2. **Timeline / audit log** (stage 3 of `design/lines-timeline.md`, which replaces the first plan here):
   - every button logs every button's events in a flash ring (6-byte records, with base records carrying the
     full network time), so any one button can give the whole night;
   - a page catches up from the button it's connected to, plus a "log tail" item for missed changes;
   - a row per button with time across, a who's-winning strip, a summary table, zoom;
   - still wanted from the first plan: which admin sent each command, a download (CSV/JSON), and a changes list
     on the page (not announced on the button, since balance tweaks should stay quiet).
3. **Timing and sync:**
   - remove the audio start jitter (half the spread in "identify all");
   - ping round-trip sync for network time;
   - 64-bit agreement through the HELLO high word, alongside the timeline.
4. **Power, part 2:**
   - measure the real currents in each state, then tune;
   - storage-charge management on USB (below);
   - the charge-hold rework;
   - a network-wide idle rule, and a shrinking network in auto-off for multi-day events (see
     `design/power-lifecycle.md`);
   - the awake LED: a hardware approach.
5. **Audio:** 24 kHz output; the win and peek sounds wait until the button is properly on; a sound bank (several
   ADPCM clips) for recorded horns, music or voice lines; calls for more than two teams.
6. **Game clock in the page** (the wall clock and an all-buttons whistle exist):
   - round start and end, and a whistle gap (usually 5 min) with a countdown beside the wall clock;
   - optionally play the whistle on all buttons at each gap;
   - score a point per whistle for whoever owns each team-only button;
   - scores hidden from players by default.
7. **The map** (out of scope for now; button GPS stamped from the phone is the likely start).
8. **A quieter network:** a "quiet once settled" setting, and "known buttons" that stop scanning once every known
   id is fresh. See `design/ble-network.md`.
9. **Player proximity, shadow mode only:** per-button counts first, then tags and teams; log nearby BLE devices
   for post-game review, and never drive game mechanics from it until it's proven. See the notes below and
   `design/ble-network.md`.

**Parked:** Wi-Fi and remote access. iPhones work through Bluefy (tested 2026-11-26); the other options are in
`design/wifi.md`.

## Power: still open from the first design

- **Storage charge on USB:**
  - Charge normally to 4.2 V.
  - After 8 days continuously on charge, stay awake with PWR_EN low, so the cell only gets the body-diode trickle and sits well below the charger. Let it drift down to about 4.0 V.
  - Check hourly, and briefly re-enable charging to keep it at 3.8 V or more.
  - Caveat: with USB present and PWR_EN low, VSYS reads the charger, not the cell. Measuring the cell needs PWR_EN high and a moment to settle, or a hardware change (JP1).
- **Context:** games are weekly. Forgotten buttons, especially ones left full on a charger, should drift to storage charge.
- **Taps:** nobody remembers tap codes, so they stay few: 1 or 2 taps then hold to capture for a team, 3 for the
  battery, 4 for the line, and 1, 2 or 5+ to clear the display. A tap menu (an alternating-face sequence) is
  sketched in `design/wifi.md`, only if Wi-Fi is ever built.

## Player proximity notes

- **Rotating addresses:**
  - Phones use resolvable private addresses that rotate about every 15 minutes (iOS and Android both default to around 15 min). They don't rotate on every advert.
  - So "seen at respawn, then minutes later at an objective" can often link within one address period, but it breaks at each rotation.
- **Phones mostly don't advertise when idle.** What you hear is:
  - iPhones' Apple Continuity / Find My frames, whose payloads also rotate;
  - watches and earbuds;
  - fitness bands;
  - Android only when an app or feature is advertising.
- **Device names are almost never in BLE adverts.** The name is in the classic Bluetooth inquiry or the GATT device name, which needs a connection. So names won't work passively.
- **Team affiliation can't be inferred** from random devices. Realistic options:
  - a cheap beacon per player or per team (tags with fixed IDs);
  - a tiny web/app advertiser that players opt into;
  - devices "seen at team X's respawn" being tagged X for the next N minutes (heuristic; fine for shadow logging).
- Start with raw logging (address, RSSI, time, manufacturer-data type) at the respawn buttons and an objective, then look at the data after a game.

## Smaller ideas

- **Admin interference:** a hardcoded game PIN only if cheating becomes a problem. A PIN set from the page could lock one admin out by another. The audit log covers "you will be caught".
- **Remember paired buttons** (`navigator.bluetooth.getDevices()`, where Chrome supports it) and reconnect on page load.
- **BLE TX power** as a setting.
- **The speaker is good enough for music and voice:** voice lines for capture ("Purple has taken the gate") or lore cues from the audio partition.
- **Pedals:** foot-switch capture for objectives that need hands free (they're wired and logged, not used yet).
- **Props:** contacts or a potentiometer on a flag or quest item, or servos, driving a button.

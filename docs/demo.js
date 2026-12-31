// Demo mode (index.html?demo): simulated buttons, so the page can be tried without hardware.
// Five buttons run a rough copy of the firmware's game rules (clocks count down, holds fill and
// capture, the controls do what they say) and log events as the firmware does (src/main.c, "timeline").
// The simulated network is one shared log: every button's events are everyone's at once. The page
// "connects" to two of them and goes through its normal code path: events in, its own actions (events)
// out, active/passive links. The other three are only heard of through the network, as with real buttons
// out of range.
"use strict";
(() => {
  // fav: the team that mostly owns this button. steal: how often the other team's hold succeeds
  // (their other holds give up part way), so each button is mostly one colour over time.
  // Shrine starts near zero and its owner never loses it, so a win shows up within a minute.
  // Catapult is in one-timer mode: one shared clock, shown in the owner's box.
  // links: which other buttons each one hears directly (Catapult is out at the edge).
  const DEMOS = [
    { id: 0xB001, name: "Bridge", owner: 0, running: true, time: [512000, 431000], batt: 87, fav: 0, steal: 0.25, direct: true },
    { id: 0xB002, name: "Shrine", owner: 1, running: true, time: [598000, 40000], batt: 64, fav: 1, steal: 0 },
    { id: 0xB003, name: "Gate", owner: -1, running: true, time: [600000, 600000], batt: 92, fav: 1, steal: 0.3, direct: true },
    { id: 0xB004, name: "Tower", owner: 0, running: false, time: [377000, 489000], batt: 41, fav: 0, steal: 0.2 },
    { id: 0xB005, name: "Catapult", owner: 1, running: true, time: [375000, 375000], batt: 18, fav: 1, steal: 0.35, mode: MODE_ONE, mobile: true },
  ];
  const LINKS = { 0xB001: [0xB002, 0xB003, 0xB004], 0xB002: [0xB001, 0xB003, 0xB004], 0xB003: [0xB001, 0xB002, 0xB004, 0xB005],
                  0xB004: [0xB001, 0xB002, 0xB003, 0xB005], 0xB005: [0xB003, 0xB004] };
  const TICK = 100;
  const HOLD_EVERY = 9000;   // average ms between hold attempts on a button
  // (Four days in, so the battery history before the demo opened has times of its own.)
  const netMs = () => Math.round(performance.now() + 4 * 864e5);
  const HISTORY_DAYS = 3;
  // The firmware's battery % from mV (src/main.c, batt_percent), turned round: mV for a %.
  const BATT_T = [[3300, 0], [3400, 4], [3500, 9], [3600, 18], [3650, 25], [3700, 35], [3750, 45], [3800, 55], [3900, 68],
                  [4000, 80], [4100, 90], [4200, 100]];
  const mvOf = pct => {
    let i = 0;
    while (i < BATT_T.length - 2 && pct > BATT_T[i + 1][1]) i++;
    const [m0, p0] = BATT_T[i], [m1, p1] = BATT_T[i + 1];
    return Math.round(m0 + (pct - p0) * (m1 - m0) / (p1 - p0));
  };
  const sims = [];
  // The network's log: origin -> [{t, type, bytes}], in time order (buttons' and pages').
  const log = new Map();
  const u16 = v => [v & 255, v >> 8 & 255], i32 = v => [v & 255, v >> 8 & 255, v >> 16 & 255, v >> 24 & 255];

  function makeSim(d) {
    const cfg = {
      mode: d.mode ?? MODE_TWO, soundSet: 1, countUp: 0, show: 1, initial: 0, defCapture: 0,
      volume: 100, ledLevel: 255, awake: false, idle: [11, 31, 61, 121], holdMs: 3000, dur: [600000, 600000], colour: ["#9600ff", "#ffaa00"], name: d.name,
    };
    const s = {
      running: d.running, gamePaused: false, wasRunning: false, held: false,
      owner: d.owner, winner: -1, target: d.owner >= 0 ? 1 - d.owner : Math.round(Math.random()), heldMs: 0,
      holdFor: 0, stage: 0, time: d.time.slice(), batt: d.batt, power: 0, wonAt: 0,
    };
    const sim = { id: d.id, d, cfg, s, place: { mode: d.mobile ? 2 : 0, flags: 0, x: 0, y: 0 } };
    // Its line (the demo shows it; its holds don't follow the line's rule).
    const line = { id: 0, type: 0, ends: 0x21, retake: LINE_RETAKE_S, advance: LINE_ADVANCE_S, start: 0, members: [], prevMode: cfg.mode };
    const gm = () => line.id ? MODE_TEAMS : modeGame(cfg.mode);  // the mode the game runs in (a line: teams-only; the setting stays)
    const timed = () => gm() !== MODE_TEAMS;
    const share = t => { if (gm() === MODE_ONE) s.time[1 - t] = s.time[t]; };  // one timer: one shared clock
    log.set(d.id, []);
    const ev = log.get(d.id);

    // Events, made as the firmware makes them: snapshots (with the settings, line and status after), and what
    // changed since the last logged state.
    let evLast = 0, evSnap = 0, lg = {};
    function putEv(type, bytes) {
      let t = netMs();
      if (t <= evLast) t = evLast + 1;
      if (type !== EV.SNAP && (!evSnap || t - evSnap > 30 * 60000)) {
        snapshot(1);
        if ([EV.SETTINGS, EV.LINE, EV.STATUS, EV.CONNS, EV.PLACE].includes(type)) return;  // (the snapshot has just said it)
        t = Math.max(t, evLast + 1); }
      evLast = t;
      if (type === EV.SNAP) evSnap = t;
      ev.push({ t, type, bytes: Uint8Array.from(bytes) });
    }
    // flags: bit0 USB, 1 dimmed, 2 half the LEDs, 3 battery low (as the firmware's status). The USB voltage: with USB,
    // a supply of its own per button, sagging while the cell charges hard, and wandering a little with the time t.
    // Without, as src/main.c's game loop leaves it: 0 each pass, but read again in a pass that's due an ADC read
    // (every 250 ms) while the rails are on (on, or peeking), so then a status made in that pass has the unplugged
    // divider's few tens of mV (about 1 in 4 here); off or auto-off, 0.
    function vbusOf(pct, t, usb, railsOn) {
      if (!usb) return railsOn && Math.floor(t / 997) % 4 === 0 ? 10 + (Math.floor(t / 61) + d.id) % 25 : 0;
      return 4960 + (d.id * 37) % 180 - (pct < 90 ? 110 : 30) + Math.round(10 * Math.sin(t / 7e5 + d.id));
    }
    function statusBytes(pct, flags, t = netMs(), railsOn = s.power <= 1) {
      const mv = mvOf(pct), usb = flags & 1;
      const ftm = railsOn && cfg.scan & 4 ? 2 : 1;  // (its ranging, bits 4-5: fixed, or not ranging)
      return [flags | (mv < 3500 ? 8 : 0) | ftm << 4, Math.round(pct) & 255, ...u16(mv), ...u16(usb ? 4150 : mv - 15), ...u16(vbusOf(pct, t, usb, railsOn)),
        ...u16(usb ? 1000 : 25 + (d.id * 13) % 20), d.direct ? 1 : 0, 255, 30 + d.id % 12];
    }
    function connsEv() {
      const nb = LINKS[d.id];
      putEv(EV.CONNS, [nb.length, ...nb.flatMap(id => [...u16(id), (-55 - ((id * 7 + d.id) % 30)) & 255, 3])]);
    }
    function status() { putEv(EV.STATUS, statusBytes(s.batt, 0)); }
    function lineEv() {
      putEv(EV.LINE, [...u16(line.id), line.type, line.ends, ...u16(line.retake), ...u16(line.advance), line.start,
        line.members.length, ...line.members.flatMap(u16)]);
    }
    function snapshot(cause, admin = 0) {
      lg = { owner: s.owner, winner: s.winner, gp: s.gamePaused, running: s.running, power: s.power };
      putEv(EV.SNAP, [cause, s.running | s.gamePaused << 1 | s.wasRunning << 2 | cfg.countUp << 4 | (line.id ? 32 : 0), s.owner & 255,
        s.winner & 255, ...i32(Math.round(s.time[0])), ...i32(Math.round(s.time[1])), gm(), s.power, 0, 0, 0, 0, ...u16(admin)]);
      putEv(EV.SETTINGS, [...new Uint8Array(encodeConfig(cfg))]);
      lineEv();
      status();
      connsEv();
      placeEv();
    }
    function resetEv(admin = 0) {
      Object.assign(lg, { owner: s.owner, winner: s.winner, gp: s.gamePaused, running: s.running });
      putEv(EV.RESET, [s.owner & 255, s.running | s.gamePaused << 1 | s.wasRunning << 2 | cfg.countUp << 4 | (line.id ? 32 : 0),
        ...i32(Math.round(s.time[0])), ...i32(Math.round(s.time[1])), 0, 0, 0, 0, ...u16(admin)]);
    }
    // Where the map has it (the place event): u8 mode, u8 flags (bit0 a position, bit1 can range, bit2 it's x, y), i32 x, i32 y
    // (cm from the map's origin), SoftAP MAC.
    function placeEv() {
      putEv(EV.PLACE, [sim.place.mode, sim.place.flags | 2, ...i32(sim.place.x), ...i32(sim.place.y), d.id & 255, d.id >> 8, 0x5a, 0xc6, 0x2e, 0x40]);
    }
    function watch(admin) {
      if (s.owner !== lg.owner) {
        if (admin) putEv(EV.OWNER, [s.owner & 255, ...u16(admin)]);
        else { putEv(EV.CAPTURE, [s.owner & 255, 0, 0]); lg.running = true; lg.gp = false; }
        lg.owner = s.owner;
      }
      if (s.winner !== lg.winner) { putEv(EV.WIN, [s.winner & 255]); if (s.winner >= 0) lg.running = false; lg.winner = s.winner; }
      if (s.gamePaused !== lg.gp) {
        putEv(EV.GPAUSE, [+s.gamePaused, +s.wasRunning, ...u16(admin)]);
        lg.running = s.gamePaused ? false : s.wasRunning && s.winner < 0;
        lg.gp = s.gamePaused;
      }
      if (s.running !== lg.running) { putEv(EV.RUN, [+s.running, ...u16(admin)]); lg.running = s.running; }
      if (s.power !== lg.power) { putEv(EV.POWER, [s.power]); lg.power = s.power; }
    }

    function reset() {
      Object.assign(s, { running: false, held: false, heldMs: 0, owner: line.id ? line.start - 1 : cfg.initial - 1, winner: -1 });
      s.time = gm() === MODE_ONE ? [cfg.dur[0], cfg.dur[0]] : cfg.dur.slice();
      s.target = s.owner >= 0 ? 1 - s.owner : Math.round(Math.random());
    }
    // Another button's newer radio schedule: taken on and logged as a settings event (main.c, s_sched_adopt).
    sim.adoptSched = c => {
      if ((c.schedMs || 0) < (cfg.schedMs || 0) || (c.schedMs === cfg.schedMs && (c.schedBy || 0) <= (cfg.schedBy || 0))) return;
      Object.assign(cfg, schedOf(c));
      putEv(EV.SETTINGS, [...new Uint8Array(encodeConfig(cfg))]);
    };
    function setMode(m) {
      if (m === cfg.mode) return;
      cfg.mode = m;
      reset();
      snapshot(3);
    }
    // An admin action for this button (or every button), as the firmware's on_mesh_ev and handle_op.
    sim.act = (kind, v, admin) => {
      if (sim.asleep) return;
      if (kind === CMD_KIND_CONFIG) {
        const was = cfg.mode, old = schedOf(cfg), nc = parseConfig(v);
        Object.assign(cfg, nc);
        // The radio schedule, as the firmware's sched_from_write: an edit only on its own stamp (then stamped now), a
        // newer stamp as it is, otherwise its own kept; then the others take on the newest (their settings events).
        const same = ["ftmDir", "meshPhase", "trackerPeriods", "meshEvery", "periodMs"].every(k => (nc[k] || 0) === (old[k] || 0));
        if ((nc.schedMs || 0) === (old.schedMs || 0) && (nc.schedBy || 0) === (old.schedBy || 0)) {
          if (!same) { cfg.schedMs = Math.max(netMs(), (old.schedMs || 0) + 1); cfg.schedBy = d.id; }
        } else if (!((nc.schedMs || 0) > (old.schedMs || 0) || (nc.schedMs === old.schedMs && nc.schedBy > old.schedBy))) Object.assign(cfg, old);
        if (modeGame(cfg.mode) !== modeGame(was) && !line.id) reset();
        snapshot(3, admin);
        if (cfg.schedMs !== old.schedMs || cfg.schedBy !== old.schedBy) setTimeout(() => sims.forEach(x => x !== sim && x.adoptSched(cfg)), 500);
        return;
      }
      const op = v.getUint8(0);
      switch (op) {
        case OP.START: s.running = s.winner < 0; s.gamePaused = false; break;
        case OP.PAUSE: s.running = false; break;
        case OP.RESET: reset(); resetEv(admin); break;
        case OP.SET_TIME: s.time[v.getUint8(1)] = v.getInt32(2, true); share(v.getUint8(1)); break;
        case OP.ADD_TIME: { const t = v.getUint8(1); s.time[t] = Math.max(0, s.time[t] + v.getInt32(2, true)); share(t); break; }
        case OP.SET_OWNER: s.owner = v.getInt8(1); if (s.owner >= 0 && !timed() && !s.gamePaused) s.running = true; break;
        case OP.GAME_PAUSE: if (!s.gamePaused) { s.wasRunning = s.running; s.running = false; s.gamePaused = true; } break;
        case OP.GAME_RESUME: if (s.gamePaused) { s.running = s.wasRunning && s.winner < 0; s.gamePaused = false; } break;
        case OP.POWER_OFF: s.power = 2; s.running = false; break;
        case OP.POWER_ON: s.power = 0; break;
        case OP.MESH_ON: s.power = 0; if (cfg.noMesh) { cfg.noMesh = false; snapshot(3, admin); } break;
        case OP.MESH_OFF: if (!cfg.noMesh) { cfg.noMesh = true; snapshot(3, admin); } break;
        case OP.SET_PLACE: { const f = v.getUint8(2) & 5; sim.place = { mode: v.getUint8(1), flags: f & 4 ? f : 0, x: f & 4 ? v.getInt32(3, true) : 0, y: f & 4 ? v.getInt32(7, true) : 0 }; placeEv(); break; }
        case OP.FTM_OFFSET: cfg.ftmOffset = v.getInt16(1, true) / 100; snapshot(3, admin); break;
        case OP.FACTORY_OFF: setTimeout(() => { sim.asleep = true; }, 1500); break;  // deep sleep: goes silent
        case OP.RESTORE: {  // a rewind: the state as it was, into a game pause
          const w = v.getInt8(2);
          Object.assign(s, { owner: v.getInt8(1), winner: w, time: [v.getInt32(4, true), v.getInt32(8, true)],
            gamePaused: true, wasRunning: !!(v.getUint8(3) & 1) && w < 0, running: false });
          snapshot(6, admin);
          break;
        }
        case OP.SET_LINE: {
          const id = v.getUint16(1, true), n = v.getUint8(9), members = [];
          let owner = -1;
          for (let k = 0; k < n; k++) {
            members.push(v.getUint16(10 + 3 * k, true));
            if (members[k] === d.id) owner = v.getInt8(12 + 3 * k);
          }
          if (members.includes(d.id) && id) {
            const was = !!line.id;
            if (!line.id) line.prevMode = cfg.mode;
            Object.assign(line, { id, type: v.getUint8(3), ends: v.getUint8(4), retake: v.getUint16(5, true),
              advance: v.getUint16(7, true), members, start: owner === 2 ? 0 : owner >= 0 ? owner + 1 : line.start });
            if (!was && modeGame(cfg.mode) !== MODE_TEAMS) reset();  // (teams-only from now: the game resets, the setting stays)
            if (owner === 2) { s.owner = -1; s.running = false; }
            else if (owner >= 0) { s.owner = owner; s.running = true; }
          } else if (line.id && (!id || line.id === id)) {
            line.id = 0; line.members = [];
            if (modeGame(cfg.mode) !== MODE_TEAMS) reset();  // (back to its own mode, which the line never changed)
          } else break;
          snapshot(4, admin);
          break;
        }
      }
      if (op === OP.SET_TIME || op === OP.ADD_TIME) putEv(EV.CLOCK, [v.getUint8(1), ...i32(Math.round(s.time[v.getUint8(1)])), ...u16(admin)]);
      watch(admin);
    };

    // The game: clocks run, and now and then someone holds the lid down (some give up part way).
    sim.step = dt => {
      if (s.power || sim.asleep) return;
      const now = performance.now();
      if (s.running && s.winner < 0 && s.owner >= 0 && timed()) {
        s.time[s.owner] -= dt;
        if (s.time[s.owner] <= 0) { s.time[s.owner] = 0; s.winner = s.owner; s.running = false; s.wonAt = now; }
        share(s.owner);
      }
      if (s.held) {
        s.heldMs += dt;
        if (s.stage === 0 && s.heldMs >= cfg.holdMs) {  // the capture point: played, shown, logged as a stage
          s.stage = 1;
          s.owner = s.target;  // (a paused button's target is its owner, so it resumes with the same team)
          s.running = true;
          putEv(EV.STAGE, [1, ...u16(Math.round(s.heldMs))]);
        }
        if (s.heldMs >= s.holdFor) {  // let go: the result, then what it changed
          const ms = Math.round(s.heldMs);
          putEv(EV.RESULT, [...u16(ms), s.stage, s.stage ? 1 : 0]);
          watch(0);
          s.held = false; s.heldMs = 0; s.stage = 0;
          s.target = s.owner >= 0 ? 1 - s.owner : 1 - s.target;
        }
      } else if (s.winner < 0 && !s.gamePaused && !(s.owner >= 0 && !s.running) && Math.random() < dt / HOLD_EVERY) {
        // (a paused button is left alone, so the demo always shows one; Start resumes it)
        s.held = true; s.heldMs = 0; s.stage = 0;
        const succeeds = s.target === d.fav ? Math.random() < 0.85 : Math.random() < d.steal;
        s.holdFor = succeeds ? cfg.holdMs + 300 + Math.random() * 1500 : cfg.holdMs * (0.3 + Math.random() * 0.5);
        putEv(EV.PRESS, [s.target & 255, 0]);
      }
      if (!s.held) watch(0);
    };
    // The days before the demo opened, for the battery graph: each day a game session (on and awake), then idle
    // after it on this button's idle times (half the LEDs, dimmed, auto-off, off), off until the next one; some
    // charged on USB for a while (USB_H: hours from the start of the history, Gate never). Logged as the firmware would (a status when the % moves 2
    // points or a flag changes, the power when it changes), ending at the battery it starts the demo with.
    function history() {
      const STEP = 5 * 60e3, t1 = netMs() - 10 * 60e3, t0 = t1 - HISTORY_DAYS * 864e5, k = sims.length;
      const USB_H = { 0xB001: [20, 23], 0xB002: [57, 62], 0xB004: [34, 38], 0xB005: [66, 67.5] };
      const DRAIN = [4, 3, 2.5, 1, 0.15], CHARGE = 8;  // % an hour: awake, half the LEDs, dimmed, auto-off, off; on USB
      const [half, dim, auto, off] = cfg.idle, steps = [];
      for (let t = t0; t <= t1; t += STEP) {
        const h = (t - t0) % 864e5 / 36e5, start = 2 + k * 0.5, end = start + 4;  // the session, later on each button
        const idleMin = ((h - end + 24) % 24) * 60;
        const level = h >= start && h < end ? 0 : idleMin >= off ? 4 : idleMin >= auto ? 3 : idleMin >= dim ? 2 : idleMin >= half ? 1 : 0;
        const w = USB_H[d.id], usb = !!w && t - t0 >= w[0] * 36e5 && t - t0 < w[1] * 36e5;
        steps.push({ t, level: usb && level === 4 ? 3 : level, usb });
      }
      // Worked back from the battery it has now; the draining scaled down if it would have started above 99 %.
      let scale = 1, pcts;
      for (let tries = 0; tries < 30; tries++, scale *= 0.85) {
        let p = s.batt;
        pcts = new Array(steps.length);
        for (let i = steps.length - 1; i >= 0; i--) {
          pcts[i] = p;
          const x = steps[i];
          p -= (x.usb ? CHARGE : -DRAIN[x.level] * scale) * STEP / 36e5;
        }
        if (Math.max(...pcts) <= 99) break;
      }
      const put = (t, type, bytes) => { evLast = Math.max(evLast + 1, t); ev.push({ t: evLast, type, bytes: Uint8Array.from(bytes) }); };
      let power = -1, flags = -1, logged = -100;
      steps.forEach((x, i) => {
        const pw = x.level === 4 ? 2 : x.level === 3 ? 3 : 0;  // off, auto-off, on
        const f = (x.usb ? 1 : 0) | (x.level === 2 ? 6 : x.level === 1 ? 4 : 0);
        if (i === 0) {  // its start: a snapshot (and the settings after it)
          put(x.t, EV.SNAP, [0, 0, s.owner & 255, 0xff, ...i32(s.time[0]), ...i32(s.time[1]), gm(), pw, 0, 0, 0, 0, 0, 0]);
          evSnap = evLast;
          put(x.t, EV.SETTINGS, [...new Uint8Array(encodeConfig(cfg))]);
        }
        if (pw !== power) { put(x.t, EV.POWER, [pw]); power = pw; }
        if (f !== flags || Math.abs(pcts[i] - logged) >= 2) { put(x.t, EV.STATUS, statusBytes(pcts[i], f, x.t, pw === 0)); flags = f; logged = pcts[i]; }
      });
    }
    sim.newGame = () => {  // back to how the demo opened
      reset();
      Object.assign(s, { owner: d.owner, running: d.running, time: d.time.slice(), gamePaused: false });
      s.target = d.owner >= 0 ? 1 - d.owner : d.fav;
      resetEv();
    };
    history();
    snapshot(0);
    putEv(EV.BOOT, [1, 1, 0, 0, 0]);
    sims.push(sim);
    return sim;
  }

  // A page's events, taken in by the button it's connected to as the firmware does (take_admin_ev): in order,
  // joined on to what the network has (the first is the page's anchor), or starting at a snapshot. An action is
  // carried out by the button(s) it's for, at once (the simulated network has no delay).
  function takeAdmin(origin, items) {
    if (!log.has(origin)) log.set(origin, []);
    const list = log.get(origin);
    let joined = false;
    for (const [t, type, body] of items) {
      const newest = list.length ? list[list.length - 1].t : 0;
      if (t <= newest) { joined = true; continue; }
      if (!joined && type !== EV.SNAP) return;
      list.push({ t, type, bytes: body });
      joined = true;
      if (type === EV.ACTION && body.length >= 4) {
        const target = body[0] | body[1] << 8, kind = body[2], v = new DataView(body.buffer, body.byteOffset + 3, body.length - 3);
        for (const x of sims) if (target === ALL || target === x.id) x.act(kind, v, origin);
      }
    }
  }

  // Devices heard (design/trackers.md, design/locating.md): a field 100 m across with the buttons on it, and devices
  // walking about: iTags (every 3.5 s, fixed addresses, each a few dB louder or quieter than the others), phones
  // (often, with addresses that change every few minutes) and the buttons' own adverts. Each button reports every
  // second every device it heard (its own index per device, the loudest as a bin, how many adverts) and how much of
  // the second it was listening, with a name record (address and advert interval) when an index is taken and a few
  // round the rest each second, as the firmware does. What's heard: path loss (-65 dBm at 1 m, exponent 2.5), a
  // few dB of scatter, and a body in the way of most adverts from carried things (0-15 dB). The page gets every
  // button's reports over its active link, as the network would bring them.
  const POS = { 0xB001: [15, 50], 0xB002: [50, 15], 0xB003: [85, 50], 0xB004: [50, 85], 0xB005: [95, 95] };
  const rnd = n => Math.floor(Math.random() * n);
  const addrOf = random => { const a = Array.from({ length: 6 }, () => rnd(256)); if (random) a[5] = a[5] & 0x3f | 0x40; return a; };
  const ivCode = ms => ms <= 20 ? 1 : Math.min(255, Math.round(1 + Math.log(ms / 20) / Math.log(1.03)));
  const rssiBin = rssi => { const r = Math.min(100, Math.max(10, -rssi)); return r < 50 ? (r - 10) >> 1 : r <= 86 ? 20 + r - 50 : 57 + ((r - 87) >> 1); };
  const field = [];
  for (let i = 0; i < 12; i++) field.push({ addr: addrOf(false), info: 1 << 2, x: rnd(100), y: rnd(100), every: 3500, lvl: (Math.random() - 0.5) * 8, body: true });
  for (let i = 0; i < 25; i++)
    field.push({ addr: addrOf(true), info: 1 | (i % 3 ? 3 : 6) << 2, x: rnd(100), y: rnd(100), every: 300, lvl: 0, body: true, rot: 120000 + rnd(180000), born: performance.now() });
  for (const d of DEMOS) field.push({ addr: [d.id & 255, d.id >> 8, 0x5a, 0xc6, 0x2e, 0x40], info: 2 << 2, x: POS[d.id][0], y: POS[d.id][1], every: 125, lvl: 3, id: d.id });
  window.demoField = field;  // (for checking the map against where they really are)
  // One advert from a device as a node hears it: its RSSI, or null (too weak, or lost).
  function hear1(f, bx, by) {
    const mu = -65 + f.lvl - 25 * Math.log10(Math.max(0.5, Math.hypot(f.x - bx, f.y - by, 1)));
    const r = mu + (Math.random() + Math.random() + Math.random() - 1.5) * 6 - (f.body && Math.random() < 0.6 ? Math.random() * 15 : 0);
    return r < -97 || Math.random() > 0.65 ? null : r;
  }
  // The adverts one node hears from one device in a period: [count, loudest] or null.
  function hear(f, bx, by, cov, ms) {
    const expect = cov * ms / (f.every + 5), n = Math.floor(expect) + (Math.random() < expect % 1 ? 1 : 0);
    let c = 0, peak = -200;
    for (let k = 0; k < n; k++) { const r = hear1(f, bx, by); if (r !== null) { c++; peak = Math.max(peak, r); } }
    return c ? [c, Math.round(peak)] : null;
  }
  const scanQ = [];  // report items, as on the air, for the page: {at, n (a running count), bytes}
  let scanN = 0;
  const reporters = new Map(DEMOS.map(d => [d.id, { idx: new Map(), devs: [], seq: rnd(256), rr: 0 }]));
  const walk = f => {
    f.dir = (f.dir ?? Math.random() * 6.3) + (Math.random() - 0.5) * 0.8;
    f.x = Math.min(100, Math.max(0, f.x + Math.cos(f.dir) * 1.5)); f.y = Math.min(100, Math.max(0, f.y + Math.sin(f.dir) * 1.5));
  };
  setInterval(() => {
    const now = performance.now();
    for (const f of field) {
      if (f.id) { [f.x, f.y] = POS[f.id]; continue; }
      walk(f);
      if (f.rot && now - f.born > f.rot) { f.addr = addrOf(true); f.born = now; }  // a phone's new address: a new device
    }
    // This second's adverts from each device (each one an interval plus a random 0-10 ms after the last).
    for (const f of field) {
      f.ads = [];
      if (f.next === undefined) f.next = now - Math.random() * f.every;
      while (f.next <= now) { if (f.next > now - 1000) f.ads.push(f.next); f.next += f.every + Math.random() * 10; }
    }
    for (const d of DEMOS) {
      // The scan stops for a while now and then (a Coded scan, a connect attempt): adverts then are unknown.
      const r = reporters.get(d.id), [bx, by] = POS[d.id], names = [], entries = [], cov = 0.85 + Math.random() * 0.15;
      const stopAt = now - 1000 + Math.random() * 1000 * cov, stopTo = stopAt + (1 - cov) * 1000, listening = t => t < stopAt || t > stopTo;
      for (const f of field) {
        if (f.id === d.id) continue;
        const key = f.addr.join(",");
        let i = r.idx.get(key), c = 0, peak = -200;
        const missed = [];
        for (const t of f.ads) {
          if (!listening(t)) continue;
          const x = hear1(f, bx, by);
          if (x === null) missed.push(t); else { c++; peak = Math.max(peak, x); }
        }
        if (c && i === undefined) {
          i = r.devs.length < 256 ? r.devs.length : r.devs.findIndex(x => now - x.last > 60000);
          if (i < 0) continue;
          for (const [k, v] of r.idx) if (v === i) r.idx.delete(k);
          r.idx.set(key, i);
          r.devs[i] = { addr: f.addr.slice(), info: f.info, iv: ivCode(f.every + 5), last: now, rssi: -200, loud: 0 };
          names.push(i);
        }
        if (i === undefined) continue;
        const dv = r.devs[i];
        if (c) { dv.last = now; dv.rssi = Math.round(peak); dv.loud = 0; entries.push([i, 0x80 | (c > 1 ? 0x40 : 0) | rssiBin(peak)]); continue; }
        if (now - dv.last > 60000 || !missed.length) continue;
        // Missed while listening: sent, unless its last was loud (then an error, as the firmware has it). A fast
        // one counts only when a whole second's adverts (two or more) all failed to come.
        if (f.every < 1000 && missed.length < 2) continue;
        if (dv.rssi >= -70) continue;
        entries.push([i, Math.min(127, missed.length)]);
      }      // Two more names a second, round the devices heard in the last minute.
      for (let k = 0, put = 0; k < r.devs.length && put < 2; k++) {
        r.rr = (r.rr + 1) % r.devs.length;
        const x = r.devs[r.rr];
        if (x && now - x.last < 60000 && !names.includes(r.rr)) { names.push(r.rr); put++; }
      }
      // Items of 100 bytes at most: header (with the listening %), names, entries as a bitmap or a list, whichever is
      // shorter (as src/scan.c).
      const t16 = Math.floor(netMs() / 100) & 0xffff;
      let body = [], nn = 0, bm = false;
      const flush = () => {
        const b = [0, ...u16(d.id), r.seq++ & 255, ...u16(t16), 3 << 5 | nn, Math.round(cov * 100) | (bm ? 128 : 0), ...body];
        b[0] = b.length - 1;
        scanQ.push({ at: now, n: ++scanN, bytes: Uint8Array.from(b) });
        body = []; nn = 0; bm = false;
      };
      for (const i of names) { if (8 + body.length + 9 > 100) flush(); body.push(i, r.devs[i].info, ...r.devs[i].addr, r.devs[i].iv); nn++; }
      entries.sort((a, b) => a[0] - b[0]);
      const top = entries.length ? entries[entries.length - 1][0] : -1, nb = (top >> 3) + 1, bmLen = 1 + nb + entries.length;
      if (entries.length && bmLen < 2 * entries.length && 8 + body.length + bmLen <= 100) {
        const bits = new Array(nb).fill(0);
        for (const [i] of entries) bits[i >> 3] |= 1 << (i & 7);
        body.push(nb, ...bits, ...entries.map(e => e[1])); bm = true;
      } else for (const [i, v] of entries) { if (8 + body.length + 2 > 100) flush(); body.push(i, v); }
      flush();
    }
    while (scanQ.length && now - scanQ[0].at > 10000) scanQ.shift();
  }, 1000);

  // A made-up stretch of the field for the scan logs: ten minutes, a second at a time, the same for every button,
  // ending now: the buttons where they are, and 12 iTags walking about (each button's log has what it would hear).
  let world = null;
  function makeWorld() {
    const secs = 600, tags = field.filter(f => f.info >> 2 === 1).map(f => ({ ...f, x: rnd(100), y: rnd(100) }));
    const btns = field.filter(f => f.id);
    const at = [];
    for (let s = 0; s < secs; s++) { tags.forEach(walk); at.push(tags.map(f => [f.x, f.y])); }
    // (t0 on the period's grid, as a node with no schedule has it: from each 2^24 ms epoch's start)
    const t = Math.round(netMs()) - secs * 1000, ep = Math.floor(t / 2 ** 24) * 2 ** 24;
    return { secs, tags, btns, at, t0: ep + Math.floor((t - ep) / 1000) * 1000 };
  }

  // FTM ranges (design/map.md): every pair every 20 s, and the mobile node (Catapult, walking up and down beside the
  // others) from each fixed one every 5 s, as range items from the initiator; the true distance with a little noise.
  let lastFull = -1e9, lastMob = -1e9;
  const rangesKept = new Map();  // "a>b" -> {a, b, cm, at}
  setInterval(() => {
    const now = performance.now(), w = POS[0xB005];
    const k = (Math.sin(now / 20000) + 1) / 2;
    w[0] = 15 + 70 * k; w[1] = 70;
    const mob = sims.filter(x => x.place.mode === 2).map(x => x.id), fixed = sims.filter(x => x.place.mode !== 2).map(x => x.id);
    const full = now - lastFull > 20000, mobile = now - lastMob > 5000;
    if (!full && !mobile) return;
    if (full) lastFull = now;
    if (mobile) lastMob = now;
    const out = new Map();
    const pair = (a, b) => {
      // (About a third get no answer, as on real buttons; the longest pair, Bridge and Catapult, more.)
      const miss = Math.random() < (Math.min(a, b) === 0xB001 && Math.max(a, b) === 0xB005 ? 0.6 : 0.35);
      const cm = miss ? 0xffff : Math.round(Math.hypot(POS[a][0] - POS[b][0], POS[a][1] - POS[b][1]) * 100 + (Math.random() - 0.5) * 100);
      if (!out.has(a)) out.set(a, []);
      out.get(a).push(...u16(b), ...u16(cm), 6);
      rangesKept.set(`${a}>${b}`, { a, b, cm, at: now });
    };
    if (full) for (let i = 0; i < DEMOS.length; i++) for (let j = i + 1; j < DEMOS.length; j++) pair(DEMOS[i].id, DEMOS[j].id);
    else for (const m of mob) for (const f of fixed) pair(f, m);
    const t16 = Math.floor(netMs() / 100) & 0xffff;
    for (const [a, body] of out) {
      const r = reporters.get(a), b = [0, ...u16(a), r.seq++ & 255, ...u16(t16), 1 << 5, ...body];
      b[0] = b.length - 1;
      scanQ.push({ at: now, n: ++scanN, bytes: Uint8Array.from(b) });
    }
  }, 500);

  // A simulated direct connection to one of the buttons: its network characteristic sends the network's
  // events to an active page, heartbeats to a passive one.
  function makeDevice(sim) {
    let active = false;
    const net = {
      fns: [],
      addEventListener(_, f) { this.fns.push(f); },
      async startNotifications() {},
      notify(bytes) { const value = new DataView(bytes.buffer); this.fns.forEach(f => f({ target: { value } })); },
      async writeValueWithResponse(data) {
        if (!device.gatt.connected) throw new Error("not connected");
        const v = new DataView(data.buffer || data, data.byteOffset || 0, data.byteLength);
        if (v.getUint8(0) !== FRAME_VERSION) return;
        const type = v.getUint8(1);
        if (type === F_HELLO) {
          active = !!(v.getUint8(9) & 1);
          if (!active) evReady = false;  // (until it says what it has again)
          const [f, dv] = frame(F_HELLO, 4);
          dv.setUint32(2, netMs() >>> 0, true); dv.setUint16(6, sim.id, true); dv.setUint8(8, K_BUTTON);
          setTimeout(() => net.notify(f), 20);
        } else if (type === F_ITEMS) {
          const items = [];
          let origin = 0;
          for (let o = 6; o + 8 <= v.byteLength;) {
            const id = v.getUint16(o, true), ver = v.getUint32(o + 3, true), len = v.getUint8(o + 7);
            const p = new Uint8Array(v.buffer, v.byteOffset + o + 8, len);
            o += 8 + len;
            if (v.getUint8(o - 8 - len + 2) !== S_EV || !len) continue;
            origin = id;
            let t = ver, body = p.slice(1);
            if (p[0] === EV.SNAP) { let hi = 0; for (let k = 4; k >= 0; k--) hi = hi * 256 + p[1 + k]; t = hi * 2 ** 24 + (ver & 0xffffff); body = p.slice(6); }
            items.push([t, p[0], body]);
          }
          if (origin) takeAdmin(origin, items);
        } else if (type === F_EVSUM) {
          // What the page has; where it has nothing, everything (a real button sends from the latest snapshot; the
          // demo sends its few days of history too, so the battery graph has something to show).
          if (v.getUint8(6) & 1) evHave.clear();
          for (let o = 7; o + 6 <= v.byteLength; o += 6) evHave.set(v.getUint16(o, true), v.getUint32(o + 2, true));
          if (v.getUint8(6) & 2) {
            for (const [o] of log) evPos.set(o, evHave.get(o) || 0);
            evReady = true;
          }
        } else if (typeof F_SLOGREQ !== "undefined" && type === F_SLOGREQ) {  // (slog.js loads after this)
          // A made-up scan log (src/slog.c): a few sectors of seconds with this button's devices in them.
          if (!demoLog) demoLog = makeLog(sim.id);
          const op = v.getUint8(6), i32le = x => [x & 255, x >> 8 & 255, x >> 16 & 255, x >>> 24];
          if (op === 0) namesQ.push({ type: F_SLOG, bytes: Uint8Array.from([0, ...i32le(1), ...i32le(1), ...i32le(demoLog.length), ...u16(demoLog.length), ...i32le(0x200000)]) });
          else {
            const after = v.getUint32(7, true), s = demoLog[after];
            if (!s) namesQ.push({ type: F_SLOG, bytes: Uint8Array.from([3]) });
            else {
              for (let o = 0; o < s.length; o += 200) namesQ.push({ type: F_SLOG, bytes: Uint8Array.from([1, ...i32le(after + 1), ...u16(o), ...s.subarray(o, o + 200)]) });
              namesQ.push({ type: F_SLOG, bytes: Uint8Array.from([2, ...i32le(after + 1), ...u16(s.length)]) });
            }
          }
        } else if (type === F_RANGEREQ) {
          const now = performance.now(), e = [...rangesKept.values()].flatMap(r => [...u16(r.a), ...u16(r.b), ...u16(r.cm), 6, ...u16(Math.round((now - r.at) / 1000))]);
          for (let k = 0; k < e.length; k += 9 * 20) namesQ.push({ type: F_RANGES, bytes: Uint8Array.from(e.slice(k, k + 9 * 20)) });
        } else if (type === F_NAMEREQ) {
          // Every button's names, as the button the page is linked to has them from the reports.
          for (const [id, r] of reporters) {
            const recs = r.devs.flatMap((x, i) => x ? [i, x.info, ...x.addr, x.iv] : []);
            for (let k = 0; k < recs.length; k += 9 * 20) namesQ.push({ type: F_NAMES2, bytes: Uint8Array.from([...u16(id), ...recs.slice(k, k + 9 * 20)]) });
          }
        } else if (type === F_LOGREQ) {
          const from = v.getUint32(6, true);
          for (const [o, list] of log) evPos.set(o, from === 1 ? 0 : snapBefore(list, from || Infinity));
          evReady = true;
        }
      },
    };
    // Events to the page: per origin, everything after what it has (the demo's network times stay well
    // inside 32 bits, so the low bits are the whole time).
    const evHave = new Map(), evPos = new Map();
    let evReady = false;
    const namesQ = [];
    let demoLog = null;
    // Sectors as the firmware writes them (src/slog.c, scan-log version 3): header (with its network time), SYNC (no
    // schedule: spans of the period, 1000 ms), SLOT records (with the advert interval), then SPAN records: what this
    // button hears of the made-up ten minutes (makeWorld).
    function makeLog(id) {
      if (!world) world = makeWorld();
      const out = [], devs = [...world.tags, ...world.btns.filter(f => f.id !== id)], [bx, by] = POS[id];
      let b = null, k = 0, expect = null;
      const sync = t => { b.push(6, 12, ...new Uint8Array(new Uint32Array([t >>> 0]).buffer), 0, ...u16(1000), 1, 0, 0, 0, 0); };
      const start = t => {
        if (b) out.push(Uint8Array.from(b));
        b = [0x53, 0x4c, 0x47, 0x31, ++k, 0, 0, 0, 1, 0, 0, 0, ...u16(id), 3, 0, ...new Uint8Array(new BigInt64Array([BigInt(t)]).buffer)];
        sync(t);
        devs.forEach((f, s) => {
          const nm = f.id ? [] : [0x69, 0x54, 0x41, 0x47];
          b.push(3, 12 + nm.length, s, f.info, ...f.addr, 0, 0, nm.length, ...nm, ivCode(f.every + 5));
        });
      };
      for (let sec = 0; sec < world.secs; sec++) {
        const t = world.t0 + sec * 1000;
        if (!b || b.length > 3900) start(t);
        else if (t !== expect) sync(t);  // (across an epoch's end: its last span is short)
        expect = Math.min(t + 1000, (Math.floor(t / 2 ** 24) + 1) * 2 ** 24);
        world.tags.forEach((f, j) => { f.x = world.at[sec][j][0]; f.y = world.at[sec][j][1]; });
        const cov = 0.85 + Math.random() * 0.15, heard = [];
        devs.forEach((f, s) => { const h = hear(f, bx, by, cov, 1000); if (h) heard.push([s, rssiBin(h[1]) << 2 | (h[0] >= 5 ? 3 : h[0] >= 3 ? 2 : h[0] - 1)]); });
        const nb = heard.length ? (heard[heard.length - 1][0] >> 3) + 1 : 0, bm = new Array(nb).fill(0);
        for (const [s] of heard) bm[s >> 3] |= 1 << (s & 7);
        b.push(2, 2 + nb + heard.length, Math.round(cov * 100), nb, ...bm, ...heard.map(h => h[1]));
      }
      out.push(Uint8Array.from(b));
      return out;
    }
    let scanAt = 0;  // the last report item sent (by its running count)
    const snapBefore = (list, t) => {  // just before the latest snapshot at or before t (or the first)
      const snaps = list.filter(e => e.type === EV.SNAP);
      const s = snaps.filter(e => e.t <= t).pop() || snaps[0];
      return s ? s.t - 1 : 0;
    };
    function evItems(budget) {
      const out = [];
      for (const [o, list] of log) {
        if (!evPos.has(o)) evPos.set(o, 0);
        let pos = evPos.get(o);
        for (const e of list) {
          if (e.t <= pos) continue;
          const body = e.type === EV.SNAP
            ? [e.type, Math.floor(e.t / 2 ** 24) & 255, 0, 0, 0, 0, ...e.bytes] : [e.type, ...e.bytes];
          if (budget < 8 + body.length) return out;
          budget -= 8 + body.length;
          out.push([o, e.t >>> 0, Uint8Array.from(body)]);
          evPos.set(o, pos = e.t);
        }
      }
      return out;
    }
    const link = { async readValue() {  // Coded both ways, 100 ms interval, 20 s timeout, some RSSI
      const v = new DataView(new ArrayBuffer(9));
      v.setUint8(0, 3); v.setUint8(1, 3); v.setUint16(2, 80, true); v.setUint16(6, 2000, true);
      v.setInt8(8, -60 - Math.round(Math.random() * 25));
      return v;
    } };
    const device = {
      name: sim.d.name, id: "demo-" + sim.d.name, addEventListener() {},
      gatt: {
        connected: false,
        async connect() { device.gatt.connected = true; return server; },
        disconnect() { device.gatt.connected = false; active = false; },
      },
    };
    const server = {
      async getPrimaryService() {
        return { async getCharacteristic(u) {
          if (u === CHR_NET) return net;
          if (u === CHR_LINK) return link;
          throw new Error("no such characteristic in the demo");
        } };
      },
    };
    let lastHb = 0;
    setInterval(() => {
      if (!device.gatt.connected) return;
      const now = performance.now();
      const send = (type, parts) => {
        const [f, dv] = frame(type, parts.reduce((n, p) => n + p.length, 0));
        dv.setUint32(2, netMs() >>> 0, true);
        let o = 6;
        for (const p of parts) { f.set(p, o); o += p.length; }
        net.notify(f);
      };
      // Answers to what the page asked on this link (a real button answers on any page link, active or not).
      while (namesQ.length) { const q = namesQ.shift(); send(q.type, [q.bytes]); }
      if (active && evReady) {
        const evs = evItems(238);
        if (evs.length) {
          const [f, dv] = frame(F_ITEMS, evs.reduce((n, e) => n + 8 + e[2].length, 0));
          dv.setUint32(2, netMs() >>> 0, true);
          let o = 6;
          for (const [id, t, body] of evs) {
            dv.setUint16(o, id, true); dv.setUint8(o + 2, S_EV); dv.setUint32(o + 3, t, true); dv.setUint8(o + 7, body.length);
            f.set(body, o + 8);
            o += 8 + body.length;
          }
          net.notify(f);
        }
        let parts = [], n = 0;
        for (const q of scanQ) {
          if (q.n <= scanAt) continue;
          if (n + q.bytes.length > 238) { send(F_SCAN, parts); parts = []; n = 0; }
          parts.push(q.bytes); n += q.bytes.length; scanAt = q.n;
        }
        if (parts.length) send(F_SCAN, parts);
      } else {
        scanAt = scanN;  // (a passive link gets none; made active, it starts from now)
      }
      if (now - lastHb > 1000) {
        lastHb = now;
        const [f, dv] = frame(F_HEARTBEAT, 4);
        dv.setUint32(2, netMs() >>> 0, true);
        net.notify(f);
      }
    }, TICK);
    return device;
  }

  for (const d of DEMOS) makeSim(d);
  let lastStep = performance.now();
  setInterval(() => {
    const now = performance.now();
    for (const x of sims) x.step(now - lastStep);
    lastStep = now;
  }, TICK);

  document.getElementById("demo-note").hidden = false;
  document.getElementById("demo-link").hidden = true;
  document.getElementById("unsupported").style.display = "none";
  document.getElementById("add").disabled = true;
  for (const x of sims) if (x.d.direct) new Link(makeDevice(x));
  // Like a real game, a won button stays won (nobody resets mid-game). The demo starts a new game on all
  // of them together once one has been won for a minute, or once 3 have stopped (won or paused) for 20 s.
  // Not while game-paused, so the game pause can be tried.
  let stoppedSince = 0;
  setInterval(() => {
    const now = performance.now();
    if (sims.some(x => x.s.gamePaused)) { stoppedSince = 0; return; }
    const stopped = sims.filter(x => x.s.winner >= 0 || !x.s.running).length >= 3;
    stoppedSince = stopped ? stoppedSince || now : 0;
    if (sims.some(x => x.s.winner >= 0 && now - x.s.wonAt > 60000) || (stoppedSince && now - stoppedSince > 20000)) {
      sims.forEach(x => { x.asleep = false; x.newGame(); });
      stoppedSince = 0;
    }
  }, 1000);
})();

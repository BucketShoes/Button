// The timeline drawn: a row per button with time across, bars in the owner's colour (hatched while stopped,
// cross-hatched while game-paused, faint while off), marks for captures, admin changes, wins and starts, and
// the lid holds under each row; a strip on top for how many buttons each team holds. Tap to see every
// button's state and clocks at that moment; mark a start and an end for a round's summary.
// The events come from index.html's `timeline`; this replays them (see design/lines-timeline.md, "Timeline").
"use strict";
(() => {
  const GAP_MS = 2 * 3600e3;  // "tonight": everything after the last gap this long with no events
  const ROW = 26, BAR = 14, STRIP = 30, AXIS = 20, NAME_W = 84;
  const NEUTRAL = "#8888";
  const MIN_FIT_MS = 3600e3;  // Tonight / All show at least an hour
  const view = { span: 0, from: "tonight", scale: 0, t0: 0, t1: 0, cursor: null, start: null, end: null, follow: true, built: null };
  const root = document.getElementById("tl-view");
  root.innerHTML = `
    <div class="row tl-ctl">
      <button data-z="2" title="Zoom out">−</button><button data-z="0.5" title="Zoom in">+</button>
      <button data-z="60000">1 min</button><button data-z="600000">10 min</button><button data-z="3600000">1 h</button>
      <button data-z="fit">Tonight</button><button data-z="all">All</button>
      <span class="note grow" id="tl-span"></span>
    </div>
    <div class="tl-grid"><div class="tl-names"></div><div class="tl-scroll"><svg class="tl-svg"></svg></div></div>
    <div class="tl-legend note"></div>
    <div id="tl-info"></div>`;
  const names = root.querySelector(".tl-names"), scroll = root.querySelector(".tl-scroll"), svg = root.querySelector(".tl-svg");
  const info = root.querySelector("#tl-info");

  // ---- time: positions are network ms as of now, with each button's later jumps taken out
  function now64() {
    let newest = 0;
    for (const l of timeline.ev.values()) if (l.length && l[l.length - 1].t > newest) newest = l[l.length - 1].t;
    const n = net.now();
    if (n === null) return newest;
    return newest ? newest + ((n - (newest >>> 0)) | 0) : n;
  }
  const wall = (pos, nowPos) => new Date(Date.now() - (nowPos - pos));
  const u16 = (d, k) => d[k] | d[k + 1] << 8;
  const i32 = (d, k) => d[k] | d[k + 1] << 8 | d[k + 2] << 16 | d[k + 3] << 24;
  const i8 = (d, k) => (d[k] << 24) >> 24;

  // Where each event goes: its stamp plus the jumps this button logged after it, up to its next power-on (the
  // time it was unpowered isn't known, so earlier ones stay where they were).
  function positions(list) {
    const at = new Array(list.length);
    let j = 0, cut = false;
    for (let i = list.length - 1; i >= 0; i--) {
      const e = list[i];
      if (cut && !(e.type === EV.SNAP && e.d[0] === 0)) { j = 0; cut = false; }
      at[i] = e.t + j;
      if (cut) { j = 0; cut = false; }
      if (e.type === EV.JUMP) j += (e.d[0] | e.d[1] << 8 | e.d[2] << 16) + e.d[3] * 2 ** 24;
      if (e.type === EV.BOOT && e.d[0] === 1) cut = true;  // a power-on start (and its snapshot just before)
    }
    return at;
  }

  // ---- replay one button's events: its state over time
  function replay(list) {
    const at = positions(list), segs = [], marks = [], holds = [], states = [];
    let s = null, from = 0, hold = null;
    const key = s => `${s.owner}|${s.run}|${s.gp}|${s.winner}|${s.power === 2}`;
    const advance = to => { if (s) run(s, to); };
    for (let i = 0; i < list.length; i++) {
      const e = list[i], d = e.d, p = at[i];
      advance(p);
      const before = s && key(s);
      switch (e.type) {
        case EV.SNAP: {
          // How long its owner has held it, running (a line's lockouts count it, like a clock): sent as the
          // network time the owner changed, moved on by the time it wasn't running, so as long before the snapshot.
          const stamp = (d[14] | d[15] << 8 | d[16] << 16) + d[17] * 2 ** 24, age = ((e.t >>> 0) - stamp) | 0;
          s = { at: p, run: !!(d[1] & 1), gp: !!(d[1] & 2), was: !!(d[1] & 4), up: !!(d[1] & 16), line: !!(d[1] & 32),
                owner: i8(d, 2), winner: i8(d, 3), clk: [i32(d, 4), i32(d, 8)], mode: d[12], power: d[13],
                owned: stamp && age >= 0 ? age : null };
          const k = { 2: "reset", 3: "settings", 4: "line", 6: "rewind" }[d[0]];
          if (k) marks.push({ p, k });
          break;
        }
        case EV.CAPTURE: if (s) { s.owner = i8(d, 0); s.run = true; s.gp = false; s.owned = 0; } marks.push({ p, k: "cap", team: i8(d, 0) }); break;
        case EV.OWNER: if (s) { s.owner = i8(d, 0); s.owned = null; } marks.push({ p, k: "admin", team: i8(d, 0) }); break;
        case EV.CLOCK: if (s) { s.clk[d[0] & 1] = i32(d, 1); if (s.mode === MODE_ONE) s.clk[1 - (d[0] & 1)] = i32(d, 1); }
          marks.push({ p, k: "admin" }); break;
        case EV.RUN: if (s) s.run = !!d[0]; if (u16(d, 1)) marks.push({ p, k: "admin" }); break;
        case EV.GPAUSE: if (s) { s.gp = !!d[0]; s.was = !!d[1]; s.run = s.gp ? false : s.was && s.winner < 0; } break;
        case EV.WIN: if (s) { s.winner = i8(d, 0); if (s.winner >= 0) s.run = false; } marks.push({ p, k: i8(d, 0) >= 0 ? "win" : "unwin", team: i8(d, 0) }); break;
        case EV.POWER: if (s) s.power = d[0]; break;
        case EV.BOOT: marks.push({ p, k: "boot" }); break;
        case EV.HOLD: hold = { a: p, team: i8(d, 0) }; break;
        case EV.RELEASE: if (hold) { holds.push({ a: hold.a, b: p, team: hold.team, took: d[2] >= 1 }); hold = null; } break;
      }
      if (s) states.push({ p, s: { ...s, clk: s.clk.slice() } });
      if (s && key(s) !== before) {
        if (segs.length) segs[segs.length - 1].b = p;
        segs.push({ a: p, b: p, owner: s.owner, run: s.run, gp: s.gp, winner: s.winner, off: s.power === 2 });
      }
      from = p;
    }
    return { at, segs, marks, holds, states, first: at.length ? at[0] : 0, last: from };
  }

  // Game time passing for one button's state, up to position `to`: while it runs, the owner's clock and how long
  // the owner has held it (the line lockouts) move on.
  function run(s, to) {
    const dt = to - s.at;
    if (s.run && dt > 0) {
      if (s.owner >= 0 && s.mode !== MODE_TEAMS) {
        s.clk[s.owner] = Math.max(0, s.clk[s.owner] + (s.up ? dt : -dt));
        if (s.mode === MODE_ONE) s.clk[1 - s.owner] = s.clk[s.owner];
      }
      if (s.owned !== null) s.owned += dt;
    }
    s.at = to;
  }

  // The state of one button at a moment (run on from the event before it).
  function stateAt(r, p) {
    let lo = 0, hi = r.states.length - 1, k = -1;
    while (lo <= hi) { const m = (lo + hi) >> 1; if (r.states[m].p <= p) { k = m; lo = m + 1; } else hi = m - 1; }
    if (k < 0) return null;
    const s = { ...r.states[k].s, clk: r.states[k].s.clk.slice() };
    run(s, p);
    return s;
  }

  function build() {
    const nowPos = now64(), rows = [];
    for (const [o, list] of timeline.ev) {
      if (!list.length) continue;
      const r = replay(list), b = buttons.get(o);
      // Until now while it's still heard from, else until it was last heard (or its last event).
      r.end = b && b.live() ? nowPos : Math.max(r.last, b && b.hot ? nowPos - b.heardAgo() : r.last);
      if (r.segs.length) r.segs[r.segs.length - 1].b = r.end;
      rows.push({ o, b, r, name: b ? b.label() : `Button-${hex4(o)}` });
    }
    rows.sort((x, y) => x.name.localeCompare(y.name));
    // Tonight: after the last long gap with nothing happening anywhere.
    const all = rows.flatMap(x => x.r.at).sort((a, b) => a - b);
    let tonight = all.length ? all[0] : nowPos;
    for (let i = 1; i < all.length; i++) if (all[i] - all[i - 1] > GAP_MS) tonight = all[i];
    return { rows, nowPos, first: all.length ? all[0] : nowPos, tonight };
  }

  const MARK_TEXT = { rewind: "↶", reset: "R", settings: "⚙", line: "L" };

  // What the marks mean (in the first button's team colours).
  function legend() {
    const r0 = { b: [...buttons.values()].find(b => b.cfg) }, c0 = colour(r0, 0), c1 = colour(r0, 1);
    const sw = (body, w = 22) => `<svg width="${w}" height="14" class="tl-lg">${body}</svg>`;
    const hat = (id, cross) => `<defs><pattern id="lg${id}" width="6" height="6" patternUnits="userSpaceOnUse" patternTransform="rotate(45)">
      <rect width="6" height="6" fill="${c0}" opacity=".18"/><line x1="0" y1="0" x2="0" y2="6" stroke="${c0}" stroke-width="2.5"/>
      ${cross ? `<line x1="0" y1="3" x2="6" y2="3" stroke="${c0}" stroke-width="1.5"/>` : ""}</pattern></defs><rect y="1" width="22" height="12" fill="url(#lg${id})"/>`;
    const items = [
      [sw(`<rect y="1" width="11" height="12" fill="${c0}"/><rect x="11" y="1" width="11" height="12" fill="${c1}"/>`), "owned, running"],
      [sw(hat("s", false)), "stopped"],
      [sw(hat("g", true)), "game paused"],
      [sw(`<rect y="4" width="22" height="6" fill="${NEUTRAL}" opacity=".6"/>`), "uncaptured"],
      [sw(`<rect y="6" width="22" height="2" fill="${NEUTRAL}"/>`), "off"],
      [sw(`<rect y="1" width="22" height="12" fill="${c1}" opacity=".65"/><text x="6" y="11" class="tl-mk">★</text>`), "won"],
      [sw(`<rect y="5" width="16" height="3" fill="${c0}"/><rect x="17" y="5" width="5" height="3" fill="${c0}" opacity=".5"/>`), "lid held (faint: let go early)"],
      [sw(`<path d="M7 2h8l-4 5z" fill="${c1}" stroke="var(--text)" stroke-width=".6"/>`), "captured"],
      [sw(`<path d="M11 1l3 3-3 3-3-3z" fill="var(--text)"/>`), "admin change"],
      [sw(`<text x="6" y="11" class="tl-mk">✕</text>`), "win undone"],
      [sw(`<text x="6" y="11" class="tl-mk">↶</text>`), "rewind"],
      [sw(`<text x="6" y="11" class="tl-mk">R</text>`), "reset"],
      [sw(`<text x="6" y="11" class="tl-mk">⚙</text>`), "settings"],
      [sw(`<text x="6" y="11" class="tl-mk">L</text>`), "line joined or left"],
      [sw(`<line x1="11" y1="0" x2="11" y2="14" stroke="var(--muted)" stroke-dasharray="2 2"/>`), "restart"],
      [sw(`<rect y="1" width="22" height="12" class="tl-range"/>`), "round"],
    ];
    const html = items.map(([icon, text]) => `<span class="tl-li">${icon} ${text}</span>`).join("") +
      `<span class="tl-li">"held": buttons each team holds (team 1 from the top)</span>`;
    const el = root.querySelector(".tl-legend");
    if (el.dataset.key !== c0 + c1) { el.innerHTML = html; el.dataset.key = c0 + c1; }
  }

  const colour = (row, team) => {
    if (team < 0) return NEUTRAL;
    const c = row.b && row.b.cfg ? row.b.cfg : [...buttons.values()].map(b => b.cfg).find(Boolean);
    return c ? c.colour[team] : team === 0 ? "#9600ff" : "#ffaa00";
  };

  // What's drawn runs from tonight's (or all) start to now; the span is how much of it fits the width (scrolled).
  // fit: all of it (and at least an hour).
  function fit(from) {
    const B = view.built;
    view.from = from;
    view.span = Math.max(MIN_FIT_MS, B.nowPos - (from === "all" ? B.first : B.tonight));
    view.follow = true;
    view.centre = null;
  }
  // A span (zoomed): on the moment picked if there is one, else the latest.
  function zoomTo(span) {
    const c = view.cursor ?? (view.follow ? null : view.t0 + (scroll.scrollLeft + scroll.clientWidth / 2) / view.scale);
    view.span = Math.min(Math.max(span, 10e3), 30 * 24 * 3600e3);
    view.centre = c;
    view.follow = c === null;
  }

  // ---- drawing
  function render() {
    if (!document.getElementById("tl-d").open) return;
    view.built = build();
    const B = view.built;
    if (!B.rows.length) { svg.innerHTML = ""; names.innerHTML = ""; info.innerHTML = view.infoHtml = ""; document.getElementById("tl-span").textContent = ""; return; }
    if (!view.span) fit("tonight");
    view.t1 = B.nowPos;
    view.t0 = Math.min(view.from === "all" ? B.first : B.tonight, view.t1 - view.span);
    if (view.cursor !== null) view.t0 = Math.min(view.t0, view.cursor);
    if (view.start !== null) view.t0 = Math.min(view.t0, view.start);
    // Zoomed far in on a long night: draw at most 150 screens' worth back from what's being looked at.
    const near = Math.min(view.cursor ?? view.t1, view.start ?? view.t1, view.centre ?? view.t1);
    view.t0 = Math.max(view.t0, near - 150 * view.span);
    view.scale = Math.max(200, scroll.clientWidth - 2) / view.span;
    legend();
    const x = p => (p - view.t0) * view.scale, W = Math.max(1, Math.ceil(x(view.t1))) + 2;
    const H = AXIS + STRIP + B.rows.length * ROW + 4;
    const out = [], defs = new Map();
    const hatch = (col, cross) => {
      const id = "h" + (cross ? "x" : "") + col.replace(/[^0-9a-z]/gi, "");
      if (!defs.has(id)) defs.set(id, `<pattern id="${id}" width="6" height="6" patternUnits="userSpaceOnUse" patternTransform="rotate(45)">
        <rect width="6" height="6" fill="${col}" opacity=".18"/><line x1="0" y1="0" x2="0" y2="6" stroke="${col}" stroke-width="2.5"/>
        ${cross ? `<line x1="0" y1="3" x2="6" y2="3" stroke="${col}" stroke-width="1.5"/>` : ""}</pattern>`);
      return `url(#${id})`;
    };

    // Axis: wall-clock ticks, about 80 px apart.
    const steps = [1e3, 5e3, 15e3, 6e4, 3e5, 6e5, 9e5, 18e5, 36e5, 72e5, 108e5, 216e5];
    const step = steps.find(s => s * view.scale >= 80) || steps[steps.length - 1];
    const wall0 = wall(view.t0, B.nowPos).getTime(), off = view.t0 - wall0;
    for (let w = Math.ceil(wall0 / step) * step; w + off <= view.t1; w += step) {
      const px = x(w + off), dt = new Date(w);
      const lab = step < 6e4 ? dt.toLocaleTimeString([], { hour: "2-digit", minute: "2-digit", second: "2-digit" })
        : dt.toLocaleTimeString([], { hour: "2-digit", minute: "2-digit" });
      out.push(`<line x1="${px}" y1="${AXIS - 4}" x2="${px}" y2="${H}" class="tl-grid-l"/><text x="${px + 2}" y="${AXIS - 7}" class="tl-ax">${lab}</text>`);
    }

    // Who's winning: buttons held per team, stacked (team 1 from the top, team 2 from the bottom).
    const edges = [...new Set(B.rows.flatMap(r => r.r.segs.flatMap(s => [s.a, s.b])))].filter(p => p <= view.t1).sort((a, b) => a - b);
    const n = B.rows.length, y0 = AXIS;
    for (let k = 0; k + 1 < edges.length; k++) {
      const a = edges[k], b = edges[k + 1];
      if (b < view.t0) continue;
      const cnt = [0, 0];
      for (const r of B.rows) {
        const sg = r.r.segs.find(s => s.a <= a && s.b > a);
        if (sg && !sg.off && sg.owner >= 0) cnt[sg.owner]++;
      }
      const xa = x(Math.max(a, view.t0)), xb = x(b), h0 = (STRIP - 6) * cnt[0] / n, h1 = (STRIP - 6) * cnt[1] / n;
      if (h0) out.push(`<rect x="${xa}" y="${y0}" width="${Math.max(0.5, xb - xa)}" height="${h0}" fill="${colour(B.rows[0], 0)}"/>`);
      if (h1) out.push(`<rect x="${xa}" y="${y0 + STRIP - 6 - h1}" width="${Math.max(0.5, xb - xa)}" height="${h1}" fill="${colour(B.rows[0], 1)}"/>`);
    }

    // The round being looked at: behind the bars, so it shows between them without covering the marks.
    if (view.start !== null || view.end !== null) {
      const a = Math.max(view.start ?? view.t0, view.t0), b = view.end ?? view.t1, top = AXIS + STRIP;
      out.push(`<rect x="${x(a)}" y="${top}" width="${Math.max(1, x(b) - x(a))}" height="${H - top}" class="tl-range"/>`);
      if (view.start !== null) out.push(`<line x1="${x(a)}" y1="${AXIS}" x2="${x(a)}" y2="${H}" class="tl-range-e"/>`);
      if (view.end !== null) out.push(`<line x1="${x(b)}" y1="${AXIS}" x2="${x(b)}" y2="${H}" class="tl-range-e"/>`);
    }

    // A row per button.
    B.rows.forEach((row, i) => {
      const yt = AXIS + STRIP + i * ROW, yb = yt + (ROW - BAR) / 2 - 2;
      for (const s of row.r.segs) {
        if (s.b < view.t0 || s.a > view.t1) continue;
        const xa = x(Math.max(s.a, view.t0)), w = Math.max(0.5, x(Math.min(s.b, view.t1)) - xa);
        const col = colour(row, s.winner >= 0 ? s.winner : s.owner);
        if (s.off) out.push(`<rect x="${xa}" y="${yb + BAR / 2 - 1}" width="${w}" height="2" fill="${NEUTRAL}"/>`);
        else if (s.owner < 0 && s.winner < 0) out.push(`<rect x="${xa}" y="${yb + 3}" width="${w}" height="${BAR - 6}" fill="${NEUTRAL}" opacity=".6"/>`);
        else if (s.winner >= 0 || s.run) out.push(`<rect x="${xa}" y="${yb}" width="${w}" height="${BAR}" fill="${col}"${s.winner >= 0 ? ' class="tl-won"' : ""}/>`);
        else out.push(`<rect x="${xa}" y="${yb}" width="${w}" height="${BAR}" fill="${hatch(col, s.gp)}"/>`);
      }
      for (const h of row.r.holds) {
        if (h.b < view.t0 || h.a > view.t1) continue;
        const xa = x(Math.max(h.a, view.t0));
        out.push(`<rect x="${xa}" y="${yb + BAR + 2}" width="${Math.max(1, x(h.b) - xa)}" height="3" fill="${colour(row, h.team)}" opacity="${h.took ? 1 : .5}"/>`);
      }
      for (const m of row.r.marks) {
        if (m.p < view.t0 || m.p > view.t1) continue;
        const px = x(m.p);
        if (m.k === "cap") out.push(`<path d="M${px - 4} ${yb - 5}h8l-4 5z" fill="${colour(row, m.team)}" stroke="var(--text)" stroke-width=".6"/>`);
        else if (m.k === "admin") out.push(`<path d="M${px} ${yb - 6}l3 3-3 3-3-3z" fill="var(--text)"/>`);
        else if (m.k === "win") out.push(`<text x="${px - 5}" y="${yb + BAR - 2}" class="tl-mk">★</text>`);
        else if (m.k === "unwin") out.push(`<text x="${px - 4}" y="${yb + BAR - 2}" class="tl-mk">✕</text>`);
        else if (MARK_TEXT[m.k])
          out.push(`<text x="${px - 4}" y="${yb + BAR - 2}" class="tl-mk">${MARK_TEXT[m.k]}</text>`);
        else if (m.k === "boot") out.push(`<line x1="${px}" y1="${yt}" x2="${px}" y2="${yt + ROW}" stroke="var(--muted)" stroke-dasharray="2 2"/>`);
      }
    });

    // The moment picked.
    if (view.cursor !== null) out.push(`<line x1="${x(view.cursor)}" y1="${AXIS - 4}" x2="${x(view.cursor)}" y2="${H}" class="tl-cur"/>`);

    const keep = scroll.scrollLeft;
    svg.setAttribute("width", W);
    svg.setAttribute("height", H);
    svg.innerHTML = `<defs>${[...defs.values()].join("")}</defs>${out.join("")}`;
    names.innerHTML = `<div style="height:${AXIS}px"></div><div class="tl-nm note" style="height:${STRIP}px">held</div>` +
      B.rows.map(r => `<div class="tl-nm" style="height:${ROW}px" title="${escHtml(r.name)}">${escHtml(r.name)}</div>`).join("");
    scroll.scrollLeft = view.centre !== null && view.centre !== undefined ? x(view.centre) - scroll.clientWidth / 2 : view.follow ? W : keep;
    view.centre = null;
    const span = view.span;
    document.getElementById("tl-span").textContent =
      `${span >= 36e5 ? (span / 36e5).toFixed(1) + " h" : Math.round(span / 6e4) + " min"} shown`;
    renderInfo();
  }

  // ---- the moment tapped, and the round
  function renderInfo() {
    const B = view.built;
    if (!B) return;
    const parts = [];
    if (view.cursor !== null) {
      const p = view.cursor;
      // Steps to move it by, from how much is shown: a small one (about 1/40 of the width) and a big one.
      const nice = [1e3, 5e3, 10e3, 30e3, 60e3, 120e3, 300e3, 600e3, 900e3, 1800e3, 3600e3];
      const pick = ms => nice.filter(n => n <= ms).pop() || nice[0];
      const small = pick(view.span / 40), big = Math.max(pick(view.span / 6), small * 2);
      const lab = ms => ms < 60e3 ? `${ms / 1000} s` : ms < 3600e3 ? `${ms / 60e3} min` : `${ms / 3600e3} h`;
      parts.push(`<div class="row tl-seek"><button data-s="prev" title="The event before">◀ event</button>
        <button data-s="${-big}">−${lab(big)}</button><button data-s="${-small}">−${lab(small)}</button>
        <b>${wall(p, B.nowPos).toLocaleTimeString()}</b>
        <button data-s="${small}">+${lab(small)}</button><button data-s="${big}">+${lab(big)}</button>
        <button data-s="next" title="The event after">event ▶</button></div>
        <div class="row"><button data-r="start">Round starts here</button><button data-r="end">Round ends here</button>
        <button data-r="rewind" class="danger">Rewind to here…</button></div>`);
      parts.push(`<div class="tl-tab">` + B.rows.map(r => {
        const s = stateAt(r.r, p);
        if (!s) return `<div>${escHtml(r.name)}</div><div class="note">not known</div>`;
        const st = s.power === 2 ? "off" : s.winner >= 0 ? `${teamName(s.winner)} won` :
          s.owner < 0 ? "uncaptured" : `${teamName(s.owner)}${s.run ? "" : s.gp ? ", game paused" : ", stopped"}`;
        const clk = s.mode === MODE_TEAMS ? "" : s.mode === MODE_ONE ? fmtMs(s.clk[0], true) : `${fmtMs(s.clk[0], true)} / ${fmtMs(s.clk[1], true)}`;
        return `<div>${escHtml(r.name)}</div><div><span class="swatch" style="background:${colour(r, s.winner >= 0 ? s.winner : s.owner)}"></span> ${st} ${clk}</div>`;
      }).join("") + `</div>`);
    }
    if (view.start !== null || view.end !== null) {
      const a = view.start ?? B.first, b = view.end ?? B.nowPos;
      parts.push(`<div class="row"><b>Round</b> ${wall(a, B.nowPos).toLocaleTimeString()} – ${wall(b, B.nowPos).toLocaleTimeString()}
        (${fmtMs(b - a)}) <button data-r="clear">Clear</button></div>` + summary(B, a, b));
    }
    const html = parts.join("");
    if (html !== view.infoHtml) info.innerHTML = view.infoHtml = html;  // (unchanged: its buttons stay put for a tap)
  }

  // Per button and per team between a and b: time held (owned while running), captures, owner changes, the
  // longest it was held by one team without a change of owner.
  function summary(B, a, b) {
    const tot = [{ held: 0, caps: 0, long: 0 }, { held: 0, caps: 0, long: 0 }];
    const fmt = ms => ms ? fmtMs(ms) : "–";
    const rows = B.rows.map(r => {
      const held = [0, 0], long = [0, 0];
      let caps = 0, swaps = 0, runOwner = -2, runLen = 0;
      for (const s of r.r.segs) {
        const sa = Math.max(s.a, a), sb = Math.min(s.b, b);
        if (sb <= sa) continue;
        if (s.owner !== runOwner) { runOwner = s.owner; runLen = 0; }
        if (s.owner >= 0 && s.run && !s.off) {
          held[s.owner] += sb - sa;
          runLen += sb - sa;
          long[s.owner] = Math.max(long[s.owner], runLen);
        }
      }
      let last = null;
      for (let i = 0; i < r.r.states.length; i++) {
        const st = r.r.states[i];
        if (st.p > b) break;
        if (st.p >= a && last !== null && st.s.owner !== last) swaps++;
        last = st.s.owner;
      }
      for (const m of r.r.marks) if (m.k === "cap" && m.p >= a && m.p <= b) { caps++; if (m.team >= 0) tot[m.team].caps++; }
      for (const t of [0, 1]) { tot[t].held += held[t]; tot[t].long = Math.max(tot[t].long, long[t]); }
      return `<tr><td>${escHtml(r.name)}</td><td>${fmt(held[0])}</td><td>${fmt(held[1])}</td><td>${caps}</td><td>${swaps}</td>
        <td>${fmt(long[0])}</td><td>${fmt(long[1])}</td></tr>`;
    });
    return `<div class="tl-sum"><table><tr><th></th><th>Held T1</th><th>Held T2</th><th>Captures</th><th>Owner changes</th>
      <th>Longest T1</th><th>Longest T2</th></tr>${rows.join("")}
      <tr class="tl-tot"><td>Teams</td><td>${fmt(tot[0].held)}</td><td>${fmt(tot[1].held)}</td><td>${tot[0].caps + tot[1].caps}</td><td></td>
      <td>${fmt(tot[0].long)}</td><td>${fmt(tot[1].long)}</td></tr></table></div>`;
  }

  // ---- controls
  root.querySelector(".tl-ctl").addEventListener("click", e => {
    const z = e.target.closest("button") && e.target.closest("button").dataset.z;
    if (!z || !view.built) return;
    if (z === "fit" || z === "all") fit(z === "all" ? "all" : "tonight");
    else if (+z < 10) zoomTo(view.span * +z);  // − and +: a factor
    else zoomTo(+z);                           // 1 min, 10 min, 1 h: that much across
    render();
  });
  // Scrolled back from the right-hand end: stop following now.
  scroll.addEventListener("scroll", () => {
    view.follow = scroll.scrollLeft + scroll.clientWidth >= scroll.scrollWidth - 4;
  });
  svg.addEventListener("click", e => {
    const r = svg.getBoundingClientRect();
    view.cursor = view.t0 + (e.clientX - r.left) / view.scale;
    render();
  });
  // ---- rewind: for a game that was in effect stopped (a medical stop, say) but nobody pressed pause. Pause the
  // game, set every button to its state at the moment picked (owner, winner, clocks, its line lockout, whether it
  // runs at the resume), and leave it paused: Resume game carries on from there on all of them at once. Each
  // button logs it as a snapshot ("rewind"), so the timeline still shows what really happened, then the rewind.
  // Anywhere in the timeline: the snapshots and events give the whole game state at any moment. Across a reset it
  // simply sets the state back. Across a settings change, the mode and whether the clocks count up are put back
  // too (in the snapshots), with the button's other settings as they are now (the log doesn't keep those). Not
  // across a line change: which line a button was in, and where, isn't in the log.
  function rewind() {
    const B = view.built, p = view.cursor;
    if (!B || p === null) return;
    if (!net.up().length) return alert("Not connected to any button.");
    const blocked = [], unknown = [], plan = [];
    for (const r of B.rows) {
      const s = stateAt(r.r, p);
      if (!s) { unknown.push(r.name); continue; }
      const m = r.r.marks.find(m => m.p > p && m.k === "line");
      if (m) { blocked.push(`${r.name}: joined or left a line at ${wall(m.p, B.nowPos).toLocaleTimeString()}`); continue; }
      const c = r.b && r.b.cfg;
      const modeChange = c && (c.mode !== s.mode || !!c.countUp !== s.up);
      if (!c && r.r.marks.some(m => m.p > p && m.k === "settings")) {
        blocked.push(`${r.name}: its settings changed since, and this page hasn't got them yet`);
        continue;
      }
      plan.push({ r, s, c, modeChange });
    }
    if (blocked.length) return alert("Can't rewind to then:\n\n" + blocked.join("\n"));
    if (!plan.length) return alert("No button's state is known at that moment.");
    const MODES = ["teams only", "one timer", "two timers"];
    const lines = plan.map(({ r, s, modeChange }) => {
      const st = s.winner >= 0 ? `${teamName(s.winner)} won` : s.owner < 0 ? "uncaptured" : `${teamName(s.owner)}${s.run ? "" : ", stopped"}`;
      const clk = s.mode === MODE_TEAMS ? "" : s.mode === MODE_ONE ? " " + fmtMs(s.clk[0], true) : ` ${fmtMs(s.clk[0], true)} / ${fmtMs(s.clk[1], true)}`;
      return `${r.name}: ${st}${clk}${modeChange ? ` (back to ${MODES[s.mode] || s.mode}, counting ${s.up ? "up" : "down"})` : ""}`;
    });
    if (!confirm(`Rewind every button to ${wall(p, B.nowPos).toLocaleTimeString()}?\n\n${lines.join("\n")}` +
      (unknown.length ? `\n\nNot known then, left as they are: ${unknown.join(", ")}` : "") +
      "\n\nThe game is paused first and stays paused: press Resume game when play starts again.")) return;
    net.command(ALL, CMD_KIND_OP, cmd(OP.GAME_PAUSE));
    for (const { r, s, c, modeChange } of plan) {
      // (a mode change resets the game on the button, so it goes first; the restore then sets the state)
      if (modeChange) net.command(r.o, CMD_KIND_CONFIG, new Uint8Array(encodeConfig({ ...c, mode: s.mode, countUp: s.up ? 1 : 0 })));
      const owned = s.owned !== null && s.owned !== undefined ? Math.min(Math.round(s.owned), 0xfffffffe) : 0xffffffff;
      net.command(r.o, CMD_KIND_OP, cmd(OP.RESTORE, ["i8", s.owner], ["i8", s.winner], ["u8", s.run || (s.gp && s.was) ? 1 : 0],
        ["i32", Math.round(s.clk[0])], ["i32", Math.round(s.clk[1])], ["u32", owned]));
    }
  }

  // The moment picked: by a second, or to the event before or after it.
  function seek(how) {
    const B = view.built;
    if (!B || view.cursor === null) return;
    if (how === "prev" || how === "next") {
      const all = B.rows.flatMap(r => r.r.at).sort((a, b) => a - b);
      const t = how === "prev" ? all.filter(x => x < view.cursor - 1).pop() : all.find(x => x > view.cursor + 1);
      if (t !== undefined) view.cursor = t;
    } else {
      view.cursor = Math.min(B.nowPos, view.cursor + +how);
    }
    render();
  }

  info.addEventListener("click", e => {
    const b = e.target.closest("button");
    if (b && b.dataset.s) return seek(b.dataset.s);
    if (b && b.dataset.r === "rewind") return rewind();
    if (!b || !b.dataset.r) return;
    if (b.dataset.r === "start") view.start = view.cursor;
    if (b.dataset.r === "end") view.end = view.cursor;
    if (b.dataset.r === "clear") view.start = view.end = null;
    if (view.start !== null && view.end !== null && view.end < view.start) [view.start, view.end] = [view.end, view.start];
    render();
  });

  // Drawn with the list (and every few seconds, for the bars running on to now).
  const listRender = timeline.render.bind(timeline);
  timeline.render = () => { listRender(); render(); };
  setInterval(() => { if (view.follow) render(); }, 5000);
  window.tlView = { render, stateAt: (o, p) => { const r = view.built && view.built.rows.find(x => x.o === o); return r ? stateAt(r.r, p) : null; } };
})();

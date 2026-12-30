// The timeline drawn: a row per button with time across, bars in the owner's colour (hatched while stopped,
// cross-hatched while game-paused, faint while off), marks for captures, admin changes, wins and starts, and
// the lid presses under each row; a strip on top for how many buttons each team owns. Tap to see every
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

  // ---- time: positions are network ms as of now, with each button's later jumps taken out (TL, in index.html)
  const now64 = () => TL.nowPos();
  const wall = (pos, nowPos) => new Date(Date.now() - (nowPos - pos));
  const DAY = 864e5;
  // "Thu 10" (with month: "Thu 10 Dec"), in the phone's language (built up: some locales put the day first).
  const dayText = (d, month) => `${d.toLocaleDateString([], { weekday: "short" })} ${d.getDate()}` +
    (month ? ` ${d.toLocaleDateString([], { month: "short" })}` : "");
  // A moment in words: its time, with the day when it isn't today.
  const when = d => (d.toDateString() === new Date().toDateString() ? "" : dayText(d, true) + " ") + d.toLocaleTimeString();
  const stateAt = TL.stateAt;

  function build() {
    const nowPos = now64(), rows = [];
    for (const [o, r0] of timeline.replays) {  // (buttons only: a page's own events are its actions)
      if (!r0.at.length) continue;
      const b = buttons.get(o), r = { ...r0, segs: r0.segs.map(s => ({ ...s })) };
      // Until now while it's reachable, else until its last event.
      r.end = b && b.live() ? nowPos : r.last;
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
      [sw(`<rect y="5" width="16" height="3" fill="${c0}"/><rect x="17" y="5" width="5" height="3" fill="${c0}" opacity=".5"/>`), "lid pressed (faint: let go early)"],
      [sw(`<rect x="1" y="5" width="20" height="3" fill="none" stroke="${c0}" stroke-dasharray="3 2"/>`), "still pressed (not final)"],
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
      `<span class="tl-li">"owned": buttons each team owns (team 1 from the top)</span>`;
    const el = root.querySelector(".tl-legend");
    if (el.dataset.key !== c0 + c1) { el.innerHTML = html; el.dataset.key = c0 + c1; }
  }

  const colour = (row, team) => {
    if (team < 0) return NEUTRAL;
    const c = row.b && row.b.cfg ? row.b.cfg : [...buttons.values()].map(b => b.cfg).find(Boolean);
    return c ? c.colour[team] : team === 0 ? "#9600ff" : "#ffaa00";
  };

  // What's drawn runs from the first event to now (see render); the span is how much of it fits the width
  // (scrolled). fit: tonight's or all of it (and at least an hour).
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
    // What's being looked at stays where it is on the screen when it's drawn again (unless following now).
    const mid = view.scale && !view.follow ? view.t0 + (scroll.scrollLeft + scroll.clientWidth / 2) / view.scale : null;
    const anchor = view.centre ?? mid;
    view.t1 = B.nowPos;
    // From the first event, so scrolling reaches all of it; zoomed far in, at most 150 screens' worth back from
    // what's being looked at, drawn again further back when it's scrolled near that edge (the scroll listener).
    view.t0 = Math.min(B.first, view.t1 - view.span);
    const near = Math.min(view.cursor ?? view.t1, view.start ?? view.t1, anchor ?? view.t1);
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

    // Axis: local-time ticks at least 80 px apart, counted from each local midnight (days by the calendar). A tick
    // at midnight, and every tick a day or more apart, is the date.
    const steps = [1e3, 5e3, 15e3, 6e4, 3e5, 6e5, 9e5, 18e5, 36e5, 72e5, 108e5, 216e5, 432e5, DAY, 2 * DAY, 7 * DAY, 14 * DAY];
    const step = steps.find(s => s * view.scale >= 80) || steps[steps.length - 1];
    const wall0 = wall(view.t0, B.nowPos).getTime(), off = view.t0 - wall0, wEnd = view.t1 - off;
    const ticks = [], d = new Date(wall0);
    d.setHours(0, 0, 0, 0);
    if (step >= DAY) {
      for (; d.getTime() <= wEnd; d.setDate(d.getDate() + step / DAY)) if (d.getTime() >= wall0) ticks.push(d.getTime());
    } else {
      for (; d.getTime() <= wEnd; d.setDate(d.getDate() + 1)) {
        const m = d.getTime(), next = new Date(d);
        next.setDate(next.getDate() + 1);
        for (let w = m + Math.ceil(Math.max(0, wall0 - m) / step) * step; w < next.getTime() && w <= wEnd; w += step) ticks.push(w);
      }
    }
    for (const w of ticks) {
      const px = x(w + off), dt = new Date(w);
      const day = step >= DAY || (dt.getHours() === 0 && dt.getMinutes() === 0 && dt.getSeconds() === 0);
      const lab = day ? dayText(dt, step >= DAY)
        : dt.toLocaleTimeString([], step < 6e4 ? { hour: "2-digit", minute: "2-digit", second: "2-digit" } : { hour: "2-digit", minute: "2-digit" });
      out.push(`<line x1="${px}" y1="${AXIS - 4}" x2="${px}" y2="${H}" class="tl-grid-l${day ? " tl-day" : ""}"/><text x="${px + 2}" y="${AXIS - 7}" class="tl-ax${day ? " tl-day" : ""}">${lab}</text>`);
    }

    // Who's winning: buttons owned per team, stacked (team 1 from the top, team 2 from the bottom).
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
        // Full: it captured (or paused or reset); faint: let go early, or nothing; dashed: still pressed (not final).
        const hb = h.b === null ? row.r.end : h.b;
        if (hb < view.t0 || h.a > view.t1) continue;
        const xa = x(Math.max(h.a, view.t0)), w = Math.max(1, x(hb) - xa), col = colour(row, h.team);
        if (h.b === null) out.push(`<rect x="${xa}" y="${yb + BAR + 2}" width="${w}" height="3" fill="none" stroke="${col}" stroke-dasharray="3 2"/>`);
        else out.push(`<rect x="${xa}" y="${yb + BAR + 2}" width="${w}" height="3" fill="${col}" opacity="${h.result >= 1 && h.result <= 3 ? 1 : .5}"><title>${RESULT_NAME[h.result] || ""} after ${(h.ms / 1000).toFixed(1)} s</title></rect>`);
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

    // Notes (notes.js), by their wall-clock time: a pencil on the axis, tapped to open it.
    for (const n of notes.list()) {
      const p = B.nowPos - (Date.now() - n.t);
      if (p < view.t0 || p > view.t1) continue;
      const px = x(p), tip = escHtml(n.text.split("\n")[0].slice(0, 80));
      out.push(`<g class="tl-note" data-note="${escHtml(n.id)}"><title>${tip}</title><line x1="${px}" y1="${AXIS}" x2="${px}" y2="${H}" stroke="var(--accent)" stroke-dasharray="1 4"/>
        <rect x="${px - 11}" y="${AXIS - 8}" width="22" height="24"/><path d="M${px} ${AXIS + 9}l1.5-4.5 6-6 3 3-6 6z"/></g>`);
    }

    // The moment picked.
    if (view.cursor !== null) out.push(`<line x1="${x(view.cursor)}" y1="${AXIS - 4}" x2="${x(view.cursor)}" y2="${H}" class="tl-cur"/>`);

    const keep = scroll.scrollLeft;
    svg.setAttribute("width", W);
    svg.setAttribute("height", H);
    svg.innerHTML = `<defs>${[...defs.values()].join("")}</defs>${out.join("")}`;
    names.innerHTML = `<div style="height:${AXIS}px"></div><div class="tl-nm note" style="height:${STRIP}px">owned</div>` +
      B.rows.map(r => `<div class="tl-nm" style="height:${ROW}px" title="${escHtml(r.name)}">${escHtml(r.name)}</div>`).join("");
    scroll.scrollLeft = anchor !== null && anchor !== undefined ? x(anchor) - scroll.clientWidth / 2 : view.follow ? W : keep;
    view.centre = null;
    spanText();
    renderInfo();
    seen();
  }
  // What's on the screen (the scrolled window), for the battery graph under it, which takes it as its own.
  function shown() {
    if (!view.built || !view.scale) return null;
    const a = view.t0 + scroll.scrollLeft / view.scale;
    return { t0: a, t1: Math.min(view.t1, a + scroll.clientWidth / view.scale) };
  }
  const seen = () => { if (window.tlView && tlView.onShown) tlView.onShown(); };
  // How much is shown, and the day in the middle of the screen.
  function spanText() {
    const B = view.built, span = view.span;
    if (!B || !view.scale) return;
    const mid = wall(view.t0 + (scroll.scrollLeft + scroll.clientWidth / 2) / view.scale, B.nowPos);
    document.getElementById("tl-span").textContent =
      `${span >= 2 * DAY ? (span / DAY).toFixed(1) + " days" : span >= 36e5 ? (span / 36e5).toFixed(1) + " h" : Math.round(span / 6e4) + " min"} shown, ${dayText(mid, true)}`;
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
        <b>${when(wall(p, B.nowPos))}</b>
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
      parts.push(`<div class="row"><b>Round</b> ${when(wall(a, B.nowPos))} – ${when(wall(b, B.nowPos))}
        (${fmtMs(b - a)}) <button data-r="clear">Clear</button></div>` + summary(B, a, b));
    }
    const html = parts.join("");
    if (html !== view.infoHtml) info.innerHTML = view.infoHtml = html;  // (unchanged: its buttons stay put for a tap)
  }

  // Per button and per team between a and b: time owned (while running), captures, owner changes, the
  // longest it was owned by one team without a change of owner. (Owned, not the lid pressed: see r.holds for that.)
  function summary(B, a, b) {
    const tot = [{ owned: 0, caps: 0, long: 0 }, { owned: 0, caps: 0, long: 0 }];
    const fmt = ms => ms ? fmtMs(ms) : "–";
    const rows = B.rows.map(r => {
      const owned = [0, 0], long = [0, 0];
      let caps = 0, swaps = 0, runOwner = -2, runLen = 0;
      for (const s of r.r.segs) {
        const sa = Math.max(s.a, a), sb = Math.min(s.b, b);
        if (sb <= sa) continue;
        if (s.owner !== runOwner) { runOwner = s.owner; runLen = 0; }
        if (s.owner >= 0 && s.run && !s.off) {
          owned[s.owner] += sb - sa;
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
      for (const t of [0, 1]) { tot[t].owned += owned[t]; tot[t].long = Math.max(tot[t].long, long[t]); }
      return `<tr><td>${escHtml(r.name)}</td><td>${fmt(owned[0])}</td><td>${fmt(owned[1])}</td><td>${caps}</td><td>${swaps}</td>
        <td>${fmt(long[0])}</td><td>${fmt(long[1])}</td></tr>`;
    });
    return `<div class="tl-sum"><table><tr><th></th><th>Owned T1</th><th>Owned T2</th><th>Captures</th><th>Owner changes</th>
      <th>Longest T1</th><th>Longest T2</th></tr>${rows.join("")}
      <tr class="tl-tot"><td>Teams</td><td>${fmt(tot[0].owned)}</td><td>${fmt(tot[1].owned)}</td><td>${tot[0].caps + tot[1].caps}</td><td></td>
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
  // Scrolled back from the right-hand end: stop following now. Near the left-hand edge of what's drawn, with
  // more events before it: drawn again around the middle of the screen (render keeps it where it is).
  scroll.addEventListener("scroll", () => {
    view.follow = scroll.scrollLeft + scroll.clientWidth >= scroll.scrollWidth - 4;
    const B = view.built;
    if (!B) return;
    spanText();
    seen();
    if (!view.follow && scroll.scrollLeft < scroll.clientWidth && view.t0 > B.first + 1 && !view.more)
      view.more = setTimeout(() => { view.more = 0; render(); }, 50);
  });
  svg.addEventListener("click", e => {
    const n = e.target.closest("[data-note]");
    if (n) return notes.open(n.dataset.note);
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
  // too, with the button's other settings (colours, idle times and so on) left as they are now. Across a line
  // change, the lines go back to as they were (the buttons log their line whenever it changes).
  // A button the page hasn't heard for REWIND_SEEN_MS isn't in this game (gone home, or no longer one of these at all): it's
  // left out. One heard since then whose settings never came is asked about: it's put back but for its mode.
  const REWIND_SEEN_MS = 2 * 3600e3;
  function rewind() {
    const B = view.built, p = view.cursor;
    if (!B || p === null) return;
    if (!net.up().length) return alert("Not connected to any button.");
    const bare = [], gone = [], unknown = [], plan = [];
    const lkey = l => l ? [l.id, l.type, l.pdx, l.ends, l.retake, l.advance, ...l.members].join() : "";
    for (const r of B.rows) {
      if (!(r.b && r.b.live()) && B.nowPos - r.r.last > REWIND_SEEN_MS) { gone.push(r.name); continue; }
      const s = stateAt(r.r, p);
      if (!s) { unknown.push(r.name); continue; }
      const c = (r.b && r.b.cfg) || r.r.cfg;
      if (!c) bare.push(r.name);
      const then = TL.lineAt(r.r, p), lineChange = lkey(then) !== lkey(r.r.line);
      const setMode = s.set !== undefined ? s.set : s.mode;  // (the mode setting then, not the line's teams-only)
      const modeChange = !!c && (c.mode !== setMode || !!c.countUp !== s.up);
      plan.push({ r, s, c, then, lineChange, modeChange, setMode });
    }
    if (bare.length && !confirm(`This page hasn't got the settings of ${bare.join(", ")} yet, so only the owner, clocks and line there ` +
      "are put back, not the mode.\n\nDo it anyway?")) return;
    if (!plan.length) return alert("No button's state is known at that moment.");
    const MODES = MODE_NAMES;
    const text = plan.map(({ r, s, then, lineChange, modeChange, setMode }) => {
      const st = s.winner >= 0 ? `${teamName(s.winner)} won` : s.owner < 0 ? "uncaptured" : `${teamName(s.owner)}${s.run ? "" : ", stopped"}`;
      const clk = s.mode === MODE_TEAMS ? "" : s.mode === MODE_ONE ? " " + fmtMs(s.clk[0], true) : ` ${fmtMs(s.clk[0], true)} / ${fmtMs(s.clk[1], true)}`;
      return `${r.name}: ${st}${clk}${lineChange ? (then ? ` (back into line ${lineNo(then.id)}, #${then.index})` : " (out of its line)") : ""}` +
        `${modeChange ? ` (back to ${MODES[setMode] || setMode}, counting ${s.up ? "up" : "down"})` : ""}`;
    });
    if (!confirm(`Rewind every button to ${when(wall(p, B.nowPos))}?\n\n${text.join("\n")}` +
      (unknown.length ? `\n\nNot known then, left as they are: ${unknown.join(", ")}` : "") +
      (gone.length ? `\n\nNot seen for over 2 hours, left out: ${gone.join(", ")}` : "") +
      "\n\nThe game is paused first and stays paused: press Resume game when play starts again.")) return;
    // In this order on every button (they're events: none can be lost, and each button takes them in order):
    // the pause, the lines as they were then, the mode as it was then (either may reset the game), then the state.
    net.command(ALL, CMD_KIND_OP, cmd(OP.GAME_PAUSE));
    if (plan.some(x => x.lineChange)) {
      const thenLines = new Map(), nowIds = new Set();
      for (const { r, then } of plan) {
        if (then) thenLines.set(then.id, then);
        if (r.r.line) nowIds.add(r.r.line.id);
      }
      for (const l of thenLines.values()) lines.send(l, l.members.map(id => ({ id, owner: -1 })));
      for (const id of nowIds) if (!thenLines.has(id)) lines.send({ id }, []);  // (everyone in it leaves)
    }
    for (const { r, s, c, lineChange, modeChange, setMode } of plan) {
      if (c && (modeChange || lineChange)) net.command(r.o, CMD_KIND_CONFIG, new Uint8Array(encodeConfig({ ...c, mode: setMode, countUp: s.up ? 1 : 0 })));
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
  window.tlView = { render, shown, stateAt: (o, p) => { const r = view.built && view.built.rows.find(x => x.o === o); return r ? stateAt(r.r, p) : null; } };
})();

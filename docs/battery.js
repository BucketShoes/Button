// The battery graph (Timeline > Battery): every button's battery on one chart, from the status events each logs
// (src/main.c, tl_status: when its battery % moves 2 points, at most once a minute, when a status flag changes,
// and with every snapshot). The lines are the cell voltage each button estimates with no load; under the chart,
// a lane per button for how idle it was (half the LEDs, dimmed, auto-off, off: from the status flags and the power
// events) and whether USB was in. The % is worked out from the voltage (src/main.c, batt_percent): on hover.
// With "USB V" on, each button's USB voltage too (the vbus in the same reports), in a light shade of its colour.
// Time across is the timeline's above it: whatever it's zoomed and scrolled to (timeline.js, shown), so this one
// has no scrolling of its own and the hover has the whole chart.
"use strict";
(() => {
  const box = document.getElementById("tl-batt"), det = document.getElementById("tl-batt-d");
  const PLOT_H = 240, TOP = 6, LEFT = 78, RIGHT = 34, AXIS = 18, LANE = 14, USB_H = 4, ROW_GAP = 5;
  const LOW_MV = 3500;  // the firmware's battery-low threshold (BATT_LOW_MV)
  // A colour per button from a hash of its address (murmur3's finaliser, as src/ftm.c's shuffle): a hue, and one of
  // two chromas and two lightnesses, the same on every phone. Then, among the buttons shown together only:
  // - near matches push apart a little (at most PUSH_MAX degrees of hue each, so each stays near its own), and
  // - any still too alike after that get a line style each, solid first: a button keeps solid unless one before it
  //   (in hash order, so it's a fixed but arbitrary pick) that looks like it already has solid, and so on.
  // The battery is drawn in the colour, USB in a light shade of it, both in its style.
  const mix = o => {
    let h = o >>> 0;
    h ^= h >>> 16; h = Math.imul(h, 0x85ebca6b); h ^= h >>> 13; h = Math.imul(h, 0xc2b2ae35); h ^= h >>> 16;
    return h >>> 0;
  };
  // OKLCH, whose hue is near even to the eye (HSL's isn't: a third of its hues look green). Chroma: full or muted;
  // lightness: deeper or paler (both readable on the dark page).
  const SAT = [0.17, 0.09], LIT = [0.68, 0.81];
  const base = o => { const h = mix(o); return { h, hue: (h % 3600) / 10, s: (h >>> 20) & 1, l: (h >>> 21) & 1 }; };
  const PUSH_NEAR = 24, PUSH_MAX = 7, ALIKE = 16;  // look-distance: hue degrees, plus LEVEL_D a level differs
  const LEVEL_D = 20, STYLES = ["", "7 3", "2 3", "9 3 2 3"];
  const hueGap = (a, b) => { const d = Math.abs(a - b) % 360; return d > 180 ? 360 - d : d; };
  const lookGap = (a, b, ha = a.hue, hb = b.hue) => hueGap(ha, hb) + LEVEL_D * (Math.abs(a.s - b.s) + Math.abs(a.l - b.l));
  const colour = (b, hue, k = 0) => `oklch(${(LIT[b.l] + (1 - LIT[b.l]) * k).toFixed(3)} ${(SAT[b.s] * (1 - k * 0.6)).toFixed(3)} ${hue.toFixed(1)})`;
  // The looks of the buttons ids shown together: Map id -> {col, light, dash}.
  function looks(ids) {
    const bs = ids.map(o => ({ o, ...base(o) }));
    const hue = bs.map(b => b.hue);
    for (let it = 0; it < 20; it++) {  // a gentle push: each near pair moves apart by part of what it lacks
      const move = bs.map(() => 0);
      for (let i = 0; i < bs.length; i++) for (let j = i + 1; j < bs.length; j++) {
        const g = lookGap(bs[i], bs[j], hue[i], hue[j]);
        if (g >= PUSH_NEAR) continue;
        let dir = ((hue[j] - hue[i] + 540) % 360) - 180;  // j's side of i, signed
        if (dir === 0) dir = bs[i].h < bs[j].h ? 1 : -1;
        const f = (PUSH_NEAR - g) * 0.1 * Math.sign(dir);
        move[i] -= f; move[j] += f;
      }
      bs.forEach((b, i) => {
        const off = ((hue[i] + move[i] - b.hue + 540) % 360) - 180;
        hue[i] = (b.hue + Math.max(-PUSH_MAX, Math.min(PUSH_MAX, off)) + 360) % 360;
      });
    }
    const order = bs.map((b, i) => i).sort((i, j) => bs[i].h - bs[j].h), style = [];
    for (const i of order) {
      const taken = new Set(order.filter(j => style[j] !== undefined && lookGap(bs[i], bs[j], hue[i], hue[j]) < ALIKE).map(j => style[j]));
      let k = 0;
      while (taken.has(k) && k < STYLES.length - 1) k++;
      style[i] = k;
    }
    return new Map(bs.map((b, i) => [b.o, { col: colour(b, hue[i]), light: colour(b, hue[i], 0.55), dash: STYLES[style[i]] }]));
  }
  const da = d => d ? ` stroke-dasharray="${d}"` : "";
  // Idle states, awake included (so it isn't taken for "no reports yet"): each its own colour and a label in the lane.
  const LEVELS = [{ name: "awake", short: "on", col: "#e4dfcf", ink: "#0b0b0b" },
    { name: "half the LEDs", short: "½", col: "#3fc1c9", ink: "#0b0b0b" },
    { name: "dimmed", short: "dim", col: "#8f7cf0", ink: "#ffffff" },
    { name: "auto-off", short: "auto-off", col: "#f0b44c", ink: "#0b0b0b" },
    { name: "off", short: "off", col: "#5d566b", ink: "#ffffff" }];
  const HIDE_KEY = "battery-hidden", USB_KEY = "battery-usb", CELL_KEY = "battery-cell";
  const view = { hidden: new Set(), usb: false };
  try { for (const o of JSON.parse(localStorage.getItem(HIDE_KEY) || "[]")) view.hidden.add(o); } catch {}
  try { view.usb = localStorage.getItem(USB_KEY) === "1"; } catch {}
  view.cell = true;  // the cell voltage lines (on unless turned off)
  try { view.cell = localStorage.getItem(CELL_KEY) !== "0"; } catch {}
  // The firmware's batt_percent, worked out from the voltage (not the % in the report: it's this, truncated). Straight
  // between the table's points, and on past both ends along the end segments (below 0 %, above 100 %). pctf is
  // unrounded, for placing things on the scale; pct is what the firmware shows.
  const BATT_T = [[3300, 0], [3400, 4], [3500, 9], [3600, 18], [3650, 25], [3700, 35], [3750, 45], [3800, 55], [3900, 68],
                  [4000, 80], [4100, 90], [4200, 100]];
  const pctf = mv => {
    let i = 0;
    while (i < BATT_T.length - 2 && mv > BATT_T[i + 1][0]) i++;
    return BATT_T[i][1] + (mv - BATT_T[i][0]) * (BATT_T[i + 1][1] - BATT_T[i][1]) / (BATT_T[i + 1][0] - BATT_T[i][0]);
  };
  const pct = mv => Math.trunc(pctf(mv));
  // The scale: the % (so the flat middle of the cell's curve gets the room), but above 4.2 V (100 %) on in volts at
  // TOP_SLOPE % a mV, tighter than the % would go (10 % per 0.1 V), so a charging cell and USB take less room.
  const TOP_SLOPE = 0.035, sc = mv => mv <= 4200 ? pctf(mv) : 100 + (mv - 4200) * TOP_SLOPE;
  const SCALE_MV = [2700, 4400];  // the most the scale stretches to (-24 % .. 4.4 V)
  const USB_TOP_MV = 5600;        // with USB shown, the most it stretches up to (on past 4.2 V the scale is linear in volts)
  const sw = (col, dash) => `<svg width="18" height="10" class="tl-lg"><line x1="1" y1="5" x2="17" y2="5" stroke="${col}" stroke-width="2.5"${da(dash)}/></svg>`;
  // Both shades, battery under USB (USB only while it's shown).
  const sw2 = x => !view.usb ? sw(x.col, x.dash) : `<svg width="18" height="10" class="tl-lg"><line x1="1" y1="2.5" x2="17" y2="2.5" ` +
    `stroke="${x.colUsb}" stroke-width="2.5"${da(x.dash)}/><line x1="1" y1="7.5" x2="17" y2="7.5" stroke="${x.col}" ` +
    `stroke-width="2.5"${da(x.dash)}/></svg>`;

  box.innerHTML = `
    <div class="row bt-ctl">
      <button class="bt-cellv" title="Each button's cell voltage (the battery lines)">Cell V</button>
      <button class="bt-usbv" title="Each button's USB voltage too, in a light shade of its colour">USB V</button>
      <span class="note grow bt-span"></span></div>
    <div class="bt-chips"></div>
    <div class="bt-wrap"><svg class="bt-svg"></svg><div class="bt-tip" hidden></div></div>
    <div class="tl-legend note">
      ${LEVELS.map(l => `<span class="tl-li"><span class="bt-key" style="background:${l.col};color:${l.ink}">${l.short}</span> ${l.name}</span>`).join("")}
      <span class="tl-li"><span class="bt-key bt-usb"></span> USB in</span>
      <span class="tl-li"><svg width="22" height="10" class="tl-lg"><line x1="1" y1="5" x2="21" y2="5" stroke="var(--warn)" stroke-dasharray="3 2"/></svg> low (3.5 V)</span>
      <span class="tl-li bt-usbl"><svg width="22" height="10" class="tl-lg"><line x1="1" y1="5" x2="21" y2="5" stroke="#ccc" stroke-width="0.75"/></svg> light shade: USB voltage</span>
    </div>
    <p class="note">The lines are each button's cell voltage, estimated with no load, from its status events: one when its
      battery moves 2 %, at most once a minute, and when it dims, goes off and so on. Straight between them. Off and
      auto-off come from its power events. Tap a button above to hide or show it. USB V adds each button's USB
      voltage while it's plugged in (on the same volts; above 4.2 V the scale is even in volts). Time across is the
      timeline's above: zoom and scroll that to move this.</p>`;
  const chips = box.querySelector(".bt-chips"), svg = box.querySelector(".bt-svg"), tip = box.querySelector(".bt-tip");
  const wrap = box.querySelector(".bt-wrap");

  // One button's idle level and USB over time: [{a, b, level, usb}] from its power changes and status flags.
  function lanes(r, end) {
    const pts = [];
    for (const st of r.states) pts.push({ p: st.p, power: st.s.power });
    for (const b of r.batt) pts.push({ p: b.p, flags: b });
    pts.sort((x, y) => x.p - y.p);
    const out = [];
    let power = 0, flags = null;
    for (const x of pts) {
      if (x.power !== undefined) power = x.power;
      if (x.flags) flags = x.flags;
      // Power: 0 on, 1 peek (woken from off, showing the battery), 2 off, 3 auto-off.
      const level = power === 2 || power === 1 ? 4 : power === 3 ? 3 : flags && flags.dimmed ? 2 : flags && flags.sparse ? 1 : 0;
      const usb = !!(flags && flags.usb), last = out[out.length - 1];
      if (last && last.level === level && last.usb === usb) continue;
      if (last) last.b = x.p;
      out.push({ a: x.p, b: end, level, usb });
    }
    return out;
  }

  function render() {
    if (!document.getElementById("tl-d").open || !det.open) return;
    const nowPos = TL.nowPos(), wall = p => new Date(Date.now() - (nowPos - p));
    const all = [];
    for (const [o, r] of timeline.replays) {
      if (!r.batt.length) continue;
      const b = buttons.get(o), end = b && b.live() ? nowPos : r.last;
      all.push({ o, r, name: b ? b.label() : `Button-${hex4(o)}`, end, lanes: lanes(r, end) });
    }
    all.sort((x, y) => x.name.localeCompare(y.name) || x.o - y.o);
    const rows = all.filter(x => !view.hidden.has(x.o));
    // Shown: pushed apart among themselves; hidden (their chips): as each is alone.
    const lk = looks(rows.map(x => x.o));
    for (const x of all) { const l = lk.get(x.o) || looks([x.o]).get(x.o); x.col = l.col; x.colUsb = l.light; x.dash = l.dash; }
    const W = Math.max(240, wrap.clientWidth || 600), pw = W - LEFT - RIGHT;
    // The timeline's window (to the pixel here); with nothing on it, all of the reports up to now.
    const first = all.length ? Math.min(...all.map(x => x.r.batt[0].p)) : nowPos;
    const win = window.tlView && tlView.shown();
    let t0 = win ? win.t0 : first, t1 = win ? win.t1 : nowPos;
    if (t1 - t0 < 60e3) t1 = t0 + 60e3;
    const px1 = (t1 - t0) / pw;
    // Unchanged (no new report or power change, the same minute, the same window): left as it is, so a hover stays put.
    const key = [Math.round(t0 / px1), Math.round(t1 / px1), view.usb, view.cell, W, Math.floor(nowPos / 60e3), [...view.hidden].join("/"),
                 ...all.map(x => `${x.o}:${x.r.batt.length}:${x.lanes.length}:${x.name}`)].join();
    if (key === view.key) return;
    view.key = key;
    chips.innerHTML = all.length ? all.map(x => `<button class="bt-chip${view.hidden.has(x.o) ? " off" : ""}" data-o="${x.o}">` +
      `${sw2(x)} ${escHtml(x.name)}</button>`).join("") +
      `<button data-all="1">All</button><button data-all="0">None</button>` : "";
    if (!all.length) {
      svg.innerHTML = "";
      svg.setAttribute("height", 0);
      box.querySelector(".bt-span").textContent = "No battery reports yet.";
      view.rows = null;
      return;
    }
    const span = t1 - t0;
    // The scale (sc: the %, tighter in volts above 4.2 V), volts on the left where they
    // fall. 0..100 % at least, out to what's shown, 2.7..4.4 V at most (beyond that, drawn at the edge).
    let lo = 0, hi = 100;
    for (const x of rows) for (const b of x.r.batt) if (b.p >= t0 && b.p <= t1 && b.battMv > 0) { lo = Math.min(lo, sc(b.battMv)); hi = Math.max(hi, sc(b.battMv)); }
    lo = Math.max(sc(SCALE_MV[0]), Math.floor(lo / 10) * 10); hi = Math.min(sc(SCALE_MV[1]), Math.ceil(hi / 10) * 10);
    // USB: up over its readings while it was in. The battery's % labels stop where the battery's scale does,
    // and the plot grows taller with it so the battery keeps its room.
    const pctHi = Math.min(hi, 100);  // (% labels only up to 100: above 4.2 V the scale isn't the % any more)
    if (view.usb) {
      let uh = 0;
      for (const x of rows) for (const b of x.r.batt) if (b.p >= t0 && b.p <= t1 && b.usb && b.vbus > 0) uh = Math.max(uh, Math.min(b.vbus, USB_TOP_MV));
      if (uh) hi = Math.max(hi, Math.ceil(sc(uh) / 10) * 10);
    }
    const plotH = Math.round(PLOT_H * Math.max(1, (hi - lo) / 120));
    const topMv = Math.max(SCALE_MV[1], view.usb ? USB_TOP_MV : 0);
    const x = p => LEFT + (p - t0) / span * pw;
    const y = mv => TOP + (hi - Math.min(hi, Math.max(lo, sc(mv)))) / (hi - lo) * plotH;
    const lanesTop = TOP + plotH + AXIS + 6, rowH = LANE + USB_H + 1 + ROW_GAP;
    const H = lanesTop + rows.length * rowH;
    const out = [];

    // Time ticks about 90 px apart, with the day once the span passes one.
    const steps = [6e4, 3e5, 9e5, 18e5, 36e5, 72e5, 108e5, 216e5, 432e5, 864e5, 1728e5, 6048e5];
    const step = steps.find(s => s / span * pw >= 90) || steps[steps.length - 1];
    const w0 = wall(t0).getTime(), off = t0 - w0, tz = new Date(w0).getTimezoneOffset() * 6e4;
    for (let w = Math.ceil((w0 - tz) / step) * step + tz; w + off <= t1; w += step) {
      const d = new Date(w), time = d.toLocaleTimeString([], { hour: "2-digit", minute: "2-digit" });
      const day = d.toLocaleDateString([], { weekday: "short" }) + " " + d.getDate();
      const lab = span > 864e5 ? (step >= 864e5 ? day : `${day} ${time}`) : time, px = x(w + off);
      out.push(`<line x1="${px}" y1="${TOP}" x2="${px}" y2="${H}" class="tl-grid-l"/><text x="${px + 2}" y="${TOP + plotH + 13}" class="tl-ax">${lab}</text>`);
    }
    // Gridlines and labels on the right every 10 % (20 % when it's stretched past 0..100).
    const yp = q => TOP + (hi - q) / (hi - lo) * plotH, pstep = pctHi - lo > 110 ? 20 : 10;
    for (let q = Math.ceil(lo / pstep) * pstep; q <= pctHi; q += pstep)
      out.push(`<line x1="${LEFT}" y1="${yp(q)}" x2="${W - RIGHT}" y2="${yp(q)}" class="tl-grid-l"/>` +
        `<text x="${W - RIGHT + 4}" y="${yp(q) + 3}" class="tl-ax">${q} %</text>`);
    // Volts on the left at every 0.1 V, where each falls (unevenly); a label only where there's room for it.
    let lastY = -1e9;
    // Above the % labels (USB's part), a gridline at each labelled volt instead.
    for (let mv = Math.ceil(topMv / 100) * 100; mv >= SCALE_MV[0]; mv -= 100) {
      const q = sc(mv);
      if (q < lo - 1e-9 || q > hi + 1e-9) continue;
      const yy = yp(q);
      out.push(`<line x1="${LEFT - 3}" y1="${yy}" x2="${LEFT}" y2="${yy}" stroke="var(--muted)"/>`);
      if (yy - lastY >= 11) {
        out.push(`<text x="${LEFT - 5}" y="${yy + 3}" class="tl-ax" text-anchor="end">${(mv / 1000).toFixed(1)} V</text>`);
        if (q > pctHi + 1e-9) out.push(`<line x1="${LEFT}" y1="${yy}" x2="${W - RIGHT}" y2="${yy}" class="tl-grid-l"/>`);
        lastY = yy;
      }
    }
    if (sc(LOW_MV) > lo && sc(LOW_MV) < hi) out.push(`<line x1="${LEFT}" y1="${y(LOW_MV)}" x2="${W - RIGHT}" y2="${y(LOW_MV)}" stroke="var(--warn)" stroke-dasharray="3 2"/>`);

    // The lines: from the last report before the window, on to now while it's reachable (flat: nothing changed),
    // cut at the window's ends.
    out.push(`<clipPath id="bt-clip"><rect x="${LEFT}" y="0" width="${pw}" height="${TOP + plotH + 1}"/></clipPath><g clip-path="url(#bt-clip)">`);
    if (view.cell) for (const row of rows) {
      const pts = row.r.batt.filter(b => b.battMv > 0);
      let k = pts.findIndex(b => b.p >= t0);
      if (k < 0) k = pts.length;
      const shown = pts.slice(Math.max(0, k - 1));
      if (!shown.length) continue;
      const xy = shown.map(b => [x(Math.max(b.p, t0)), y(b.battMv)]);
      xy.push([x(row.end), xy[xy.length - 1][1]]);
      out.push(`<polyline points="${xy.map(([a, b]) => `${a.toFixed(1)},${b.toFixed(1)}`).join(" ")}" fill="none" stroke="${row.col}" ` +
        `stroke-width="2" stroke-linejoin="round"${da(row.dash)}/>`);
    }
    // USB: a run of lines while it was in (the USB flag, with a reading), each on to the report that ended it (flat: nothing reported between).
    if (view.usb) for (const row of rows) {
      const pts = row.r.batt;
      let k = pts.findIndex(b => b.p >= t0);
      if (k < 0) k = pts.length;
      const shown = pts.slice(Math.max(0, k - 1)), runs = [];
      let run = null;
      for (const b of shown) {
        if (b.usb && b.vbus > 0) { if (!run) runs.push(run = []); run.push([x(Math.max(b.p, t0)), y(b.vbus)]); }
        else if (run) { run.push([x(Math.max(b.p, t0)), run[run.length - 1][1]]); run = null; }
      }
      if (run) run.push([x(row.end), run[run.length - 1][1]]);
      for (const xy of runs) out.push(`<polyline points="${xy.map(([a, b]) => `${a.toFixed(1)},${b.toFixed(1)}`).join(" ")}" ` +
        `fill="none" stroke="${row.colUsb}" stroke-width="0.75" stroke-linejoin="round"${da(row.dash)}/>`);
    }

    out.push(`</g>`);
    // A lane per button: its idle states (labelled where there's room), and USB as a strip under it.
    rows.forEach((row, i) => {
      const ly = lanesTop + i * rowH;
      const nm = row.name.length > 11 ? row.name.slice(0, 10) + "…" : row.name;
      out.push(`<text x="${LEFT - 10}" y="${ly + LANE - 3}" class="bt-ln" text-anchor="end">${escHtml(nm)}</text>` +
        `<line x1="${LEFT - 6}" y1="${ly + 1}" x2="${LEFT - 6}" y2="${ly + LANE + USB_H}" stroke="${row.col}" stroke-width="3"${da(row.dash)}/>`);
      out.push(`<rect x="${LEFT}" y="${ly}" width="${pw}" height="${LANE}" fill="var(--bg)"/>`);
      for (const l of row.lanes) {
        if (l.b < t0 || l.a > t1) continue;
        const xa = x(Math.max(l.a, t0)), w = Math.max(.5, x(Math.min(l.b, t1)) - xa), lv = LEVELS[l.level];
        if (lv) {
          out.push(`<rect x="${xa}" y="${ly}" width="${w}" height="${LANE}" fill="${lv.col}"/>`);
          if (w >= lv.short.length * 6 + 6) out.push(`<text x="${xa + 3}" y="${ly + LANE - 3.5}" class="bt-lt" fill="${lv.ink}">${lv.short}</text>`);
        }
        if (l.usb) out.push(`<rect x="${xa}" y="${ly + LANE + 1}" width="${w}" height="${USB_H}" fill="var(--ok)"/>`);
      }
    });
    out.push(`<line class="bt-cur" x1="0" x2="0" y1="${TOP}" y2="${H}" visibility="hidden"/>`);
    svg.setAttribute("width", W);
    svg.setAttribute("height", H);
    svg.innerHTML = out.join("");
    Object.assign(view, { rows, t0, span, pw, wall, lanesTop, rowH });
    if (!tip.hidden && view.ev) hover(view.ev);  // (drawn again under a hover: the hover with it)
    box.querySelector(".bt-span").textContent = `${span >= 864e5 ? (span / 864e5).toFixed(1) + " days"
      : span >= 36e5 ? (span / 36e5).toFixed(1) + " h" : Math.round(span / 6e4) + " min"} shown`;
  }

  // Hover (or touch): every shown button's latest report at that moment.
  function hover(e) {
    view.ev = e;
    if (!view.rows || !view.rows.length) return unhover();
    const rect = svg.getBoundingClientRect(), px = e.clientX - rect.left;
    if (px < LEFT || px > rect.width - RIGHT) return unhover();
    const p = view.t0 + (px - LEFT) / view.pw * view.span;
    const cur = svg.querySelector(".bt-cur");
    cur.setAttribute("x1", px); cur.setAttribute("x2", px); cur.setAttribute("visibility", "visible");
    const lines = view.rows.map((row, i) => {
      let b = null;
      for (const q of row.r.batt) { if (q.p > p) break; b = q; }
      const l = row.lanes.filter(z => z.a <= p).pop(), lv = l ? LEVELS[l.level] : LEVELS[0];
      return `<div class="bt-tr">${sw2(row)}<span>${escHtml(row.name)}</span>` + (b
        ? `<span>${(b.battMv / 1000).toFixed(2)} V · ${pct(b.battMv)} %${b.battLow ? " · low" : ""} · ${lv.name}${b.usb ? " · USB" + (b.vbus > 0 ? ` ${(b.vbus / 1000).toFixed(2)} V` : "") : ""}</span>`
        : `<span class="note">no report yet</span>`) + `</div>`;
    });
    tip.innerHTML = `<b>${view.wall(p).toLocaleString([], { weekday: "short", hour: "2-digit", minute: "2-digit" })}</b>${lines.join("")}`;
    tip.hidden = false;
    const tw = tip.offsetWidth;
    tip.style.left = `${px + 14 + tw > rect.width ? Math.max(0, px - 14 - tw) : px + 14}px`;
    tip.style.top = `${TOP}px`;
  }
  function unhover() {
    tip.hidden = true;
    const cur = svg.querySelector(".bt-cur");
    if (cur) cur.setAttribute("visibility", "hidden");
  }
  svg.addEventListener("pointermove", hover);
  svg.addEventListener("pointerdown", hover);
  svg.addEventListener("pointerleave", unhover);

  chips.addEventListener("click", e => {
    const b = e.target.closest("button");
    if (!b) return;
    if (b.dataset.all) {
      view.hidden.clear();
      if (b.dataset.all === "0") for (const [o, r] of timeline.replays) if (r.batt.length) view.hidden.add(o);
    } else {
      const o = +b.dataset.o;
      view.hidden.has(o) ? view.hidden.delete(o) : view.hidden.add(o);
    }
    try { localStorage.setItem(HIDE_KEY, JSON.stringify([...view.hidden])); } catch {}
    render();
  });
  const usbBtn = box.querySelector(".bt-usbv"), usbLegend = box.querySelector(".bt-usbl");
  const showUsb = () => { usbBtn.classList.toggle("on", view.usb); usbLegend.style.display = view.usb ? "" : "none"; };
  showUsb();
  const cellBtn = box.querySelector(".bt-cellv");
  cellBtn.classList.toggle("on", view.cell);
  box.querySelector(".bt-ctl").addEventListener("click", e => {
    const b = e.target.closest("button");
    if (!b) return;
    if (b === usbBtn) {
      view.usb = !view.usb;
      try { localStorage.setItem(USB_KEY, view.usb ? "1" : "0"); } catch {}
      showUsb();
      return render();
    }
    if (b === cellBtn) {
      view.cell = !view.cell;
      try { localStorage.setItem(CELL_KEY, view.cell ? "1" : "0"); } catch {}
      cellBtn.classList.toggle("on", view.cell);
      return render();
    }
  });
  det.addEventListener("toggle", render);
  document.getElementById("tl-d").addEventListener("toggle", render);
  window.addEventListener("resize", () => { if (det.open) render(); });
  // Drawn with the timeline (it re-renders as events come in).
  const before = timeline.render.bind(timeline);
  timeline.render = () => { before(); render(); };
  // And whenever the timeline's window moves (zoomed, scrolled, or following now).
  if (window.tlView) tlView.onShown = render;
})();

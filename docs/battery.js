// The battery graph (Timeline > Battery): a small chart per button on one time axis, from the status events
// each button logs (src/main.c, tl_status: when its battery % moves 2 points, at most once a minute, when a
// status flag changes, and with every snapshot). The line is the cell voltage the button estimates with no load;
// under it, how idle it was (half the LEDs, dimmed, auto-off, off: from the status flags and the power events)
// and whether USB was in. The % is worked out from the voltage (src/main.c, batt_percent), so it's only on hover.
"use strict";
(() => {
  const box = document.getElementById("tl-batt"), det = document.getElementById("tl-batt-d");
  const PLOT_H = 64, LANE = 7, GAP = 2, TOP = 4, AXIS = 18, LEFT = 34, RIGHT = 6;
  const LOW_MV = 3500;  // the firmware's battery-low threshold (BATT_LOW_MV)
  // Idle levels, from awake to off: one hue, fainter for "less idle".
  const LEVELS = [null, { name: "half the LEDs", op: .25 }, { name: "dimmed", op: .45 }, { name: "auto-off", op: .7 },
                  { name: "off", op: 1 }];
  const SPANS = [["6 h", 6 * 3600e3], ["1 day", 864e5], ["3 days", 3 * 864e5], ["1 week", 7 * 864e5], ["All", 0]];
  const view = { span: 0 };
  const pct = mv => {  // the firmware's batt_percent
    const T = [[3300, 0], [3400, 4], [3500, 9], [3600, 18], [3650, 25], [3700, 35], [3750, 45], [3800, 55], [3900, 68],
               [4000, 80], [4100, 90], [4200, 100]];
    let i = 0;
    while (i < T.length - 2 && mv > T[i + 1][0]) i++;
    return Math.trunc(T[i][1] + (mv - T[i][0]) * (T[i + 1][1] - T[i][1]) / (T[i + 1][0] - T[i][0]));
  };

  box.innerHTML = `
    <div class="row bt-ctl">${SPANS.map(([l, ms]) => `<button data-span="${ms}">${l}</button>`).join("")}
      <span class="note grow bt-span"></span></div>
    <div class="tl-legend note bt-legend">
      <span class="tl-li"><svg width="22" height="14" class="tl-lg"><line x1="1" y1="7" x2="21" y2="7" stroke="var(--accent)" stroke-width="2"/></svg> cell voltage (estimated with no load)</span>
      ${LEVELS.slice(1).map(l => `<span class="tl-li"><svg width="22" height="14" class="tl-lg"><rect y="3" width="22" height="${LANE}" fill="var(--muted)" opacity="${l.op}"/></svg> ${l.name}</span>`).join("")}
      <span class="tl-li"><svg width="22" height="14" class="tl-lg"><rect y="3" width="22" height="${LANE}" fill="var(--ok)"/></svg> USB in</span>
      <span class="tl-li"><svg width="22" height="14" class="tl-lg"><line x1="1" y1="7" x2="21" y2="7" stroke="var(--warn)" stroke-dasharray="3 2"/></svg> low (3.5 V)</span>
    </div>
    <div class="bt-charts"></div>
    <div class="bt-tip" hidden></div>
    <p class="note">From each button's status events: one when its battery moves 2 %, at most once a minute (and when
      it dims, goes off and so on). Between them the line is drawn straight. Off and auto-off come from its power events.</p>`;
  const charts = box.querySelector(".bt-charts"), tip = box.querySelector(".bt-tip");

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
    const rows = [];
    for (const [o, r] of timeline.replays) {
      if (!r.batt.length) continue;
      const b = buttons.get(o);
      const end = b && b.live() ? nowPos : r.last;
      rows.push({ o, r, b, name: b ? b.label() : `Button-${hex4(o)}`, end, lanes: lanes(r, end) });
    }
    rows.sort((x, y) => x.name.localeCompare(y.name));
    if (!rows.length) {
      charts.innerHTML = `<p class="note">No battery reports yet.</p>`;
      box.querySelector(".bt-span").textContent = "";
      view.rows = view.key = null;
      return;
    }
    const first = Math.min(...rows.map(x => x.r.batt[0].p));
    const t1 = nowPos, t0 = view.span ? Math.max(first, t1 - view.span) : first, span = Math.max(t1 - t0, 60e3);
    // One voltage scale for all of them (so they compare), at least 3.3..4.2 V.
    let lo = 3300, hi = 4200;
    for (const x of rows) for (const b of x.r.batt) if (b.p >= t0 && b.battMv > 0) { lo = Math.min(lo, b.battMv); hi = Math.max(hi, b.battMv); }
    lo = Math.floor(lo / 100) * 100; hi = Math.ceil(hi / 100) * 100;
    const W = Math.max(240, charts.clientWidth || box.clientWidth || 600), pw = W - LEFT - RIGHT;
    // Unchanged (no new report or power change, the same minute): left as it is, so a hover stays put.
    const key = [view.span, W, Math.floor(nowPos / 60e3), ...rows.map(x => `${x.o}:${x.r.batt.length}:${x.lanes.length}:${x.name}`)].join();
    if (key === view.key) return;
    view.key = key;
    const x = p => LEFT + (p - t0) / span * pw, y = mv => TOP + (hi - mv) / (hi - lo) * PLOT_H;
    const H = TOP + PLOT_H + GAP + LANE + GAP + LANE + AXIS;

    // Time ticks about 90 px apart; with days in the label once the span passes a day.
    const steps = [6e4, 3e5, 9e5, 18e5, 36e5, 72e5, 108e5, 216e5, 432e5, 864e5, 1728e5, 6048e5];
    const step = steps.find(s => s / span * pw >= 90) || steps[steps.length - 1];
    const w0 = wall(t0).getTime(), off = t0 - w0, tz = new Date(w0).getTimezoneOffset() * 6e4;
    const ticks = [];
    for (let w = Math.ceil((w0 - tz) / step) * step + tz; w + off <= t1; w += step) {
      const d = new Date(w), time = d.toLocaleTimeString([], { hour: "2-digit", minute: "2-digit" });
      ticks.push({ px: x(w + off), lab: span > 864e5 ? (step >= 864e5 ? d.toLocaleDateString([], { weekday: "short", day: "numeric" })
        : `${d.toLocaleDateString([], { weekday: "short" })} ${time}`) : time });
    }
    const vticks = [];
    const vstep = hi - lo > 600 ? 200 : 100;
    for (let mv = lo; mv <= hi; mv += vstep) vticks.push(mv);

    charts.innerHTML = rows.map((row, i) => {
      const out = [];
      for (const t of ticks) out.push(`<line x1="${t.px}" y1="${TOP}" x2="${t.px}" y2="${H - AXIS}" class="tl-grid-l"/>`);
      for (const mv of vticks) out.push(`<line x1="${LEFT}" y1="${y(mv)}" x2="${W - RIGHT}" y2="${y(mv)}" class="tl-grid-l"/>` +
        `<text x="${LEFT - 4}" y="${y(mv) + 3}" class="tl-ax" text-anchor="end">${(mv / 1000).toFixed(1)}</text>`);
      if (LOW_MV > lo && LOW_MV < hi) out.push(`<line x1="${LEFT}" y1="${y(LOW_MV)}" x2="${W - RIGHT}" y2="${y(LOW_MV)}" stroke="var(--warn)" stroke-dasharray="3 2"/>`);
      const ly = TOP + PLOT_H + GAP, uy = ly + LANE + GAP;
      for (const l of row.lanes) {
        if (l.b < t0) continue;
        const xa = x(Math.max(l.a, t0)), w = Math.max(.5, x(Math.min(l.b, t1)) - xa);
        if (l.level) out.push(`<rect x="${xa}" y="${ly}" width="${w}" height="${LANE}" fill="var(--muted)" opacity="${LEVELS[l.level].op}"/>`);
        if (l.usb) out.push(`<rect x="${xa}" y="${uy}" width="${w}" height="${LANE}" fill="var(--ok)"/>`);
      }
      // The line: from the last point before the window, to now while it's reachable (flat: nothing changed).
      const pts = row.r.batt.filter(b => b.battMv > 0);
      let k = pts.findIndex(b => b.p >= t0);
      if (k < 0) k = pts.length;
      const shown = pts.slice(Math.max(0, k - 1));
      if (shown.length) {
        const xy = shown.map(b => [x(Math.max(b.p, t0)), y(b.battMv)]);
        xy.push([x(row.end), xy[xy.length - 1][1]]);
        out.push(`<polyline points="${xy.map(([a, b]) => `${a.toFixed(1)},${b.toFixed(1)}`).join(" ")}" fill="none" stroke="var(--accent)" stroke-width="2" stroke-linejoin="round"/>`);
      }
      if (i === rows.length - 1) for (const t of ticks) out.push(`<text x="${t.px + 2}" y="${H - 5}" class="tl-ax">${t.lab}</text>`);
      const last = pts[pts.length - 1], st = row.lanes[row.lanes.length - 1];
      const now = last ? `${(last.battMv / 1000).toFixed(2)} V · ${pct(last.battMv)} %${st && st.level ? " · " + LEVELS[st.level].name : ""}${last.usb ? " · USB" : ""}` : "";
      const h = i === rows.length - 1 ? H : H - AXIS + 4;
      return `<div class="bt-row"><div class="bt-name"><b>${escHtml(row.name)}</b> <span class="note">${now}</span></div>
        <svg class="bt-svg" data-i="${i}" width="${W}" height="${h}" viewBox="0 0 ${W} ${h}">${out.join("")}<line class="bt-cur" x1="0" x2="0" y1="${TOP}" y2="${H - AXIS}" visibility="hidden"/></svg></div>`;
    }).join("");
    Object.assign(view, { rows, t0, span, pw, wall });
    box.querySelector(".bt-span").textContent = `${span >= 864e5 ? (span / 864e5).toFixed(1) + " days" : (span / 36e5).toFixed(1) + " h"} shown`;
  }

  // Hover (or touch): the report nearest in time on every chart, and its values for the one under the pointer.
  function hover(e) {
    const svg = e.target.closest(".bt-svg");
    if (!svg || !view.rows) return unhover();
    const rect = svg.getBoundingClientRect(), px = e.clientX - rect.left;
    if (px < LEFT) return unhover();
    const p = view.t0 + (px - LEFT) / view.pw * view.span;
    charts.querySelectorAll(".bt-cur").forEach(l => { l.setAttribute("x1", px); l.setAttribute("x2", px); l.setAttribute("visibility", "visible"); });
    const row = view.rows[+svg.dataset.i];
    let b = null;
    for (const q of row.r.batt) { if (q.p > p) break; b = q; }  // the latest report at that moment
    const l = row.lanes.filter(z => z.a <= p).pop();
    tip.innerHTML = `<b>${escHtml(row.name)}</b> ${view.wall(p).toLocaleString([], { weekday: "short", hour: "2-digit", minute: "2-digit" })}<br>` +
      (b ? `${(b.battMv / 1000).toFixed(3)} V · ${pct(b.battMv)} %${b.battLow ? " · low" : ""}<br>` +
        `${l && l.level ? LEVELS[l.level].name : "awake, full brightness"}${b.usb ? " · USB in" : ""}<br>` +
        `<span class="note">reported ${view.wall(b.p).toLocaleTimeString([], { hour: "2-digit", minute: "2-digit" })}` +
        ` · VSYS ${(b.vsys / 1000).toFixed(2)} V${b.vbus ? ` · VBUS ${(b.vbus / 1000).toFixed(2)} V` : ""} · awake ${(b.awakePm / 10).toFixed(1)} %</span>`
        : `<span class="note">no report yet</span>`);
    tip.hidden = false;
    const br = box.getBoundingClientRect(), tw = tip.offsetWidth;
    tip.style.left = `${Math.min(Math.max(0, e.clientX - br.left + 12), br.width - tw)}px`;
    tip.style.top = `${rect.top - br.top + 4}px`;
  }
  function unhover() {
    tip.hidden = true;
    charts.querySelectorAll(".bt-cur").forEach(l => l.setAttribute("visibility", "hidden"));
  }
  charts.addEventListener("pointermove", hover);
  charts.addEventListener("pointerdown", hover);
  charts.addEventListener("pointerleave", unhover);

  box.querySelector(".bt-ctl").addEventListener("click", e => {
    const b = e.target.closest("button");
    if (!b) return;
    view.span = +b.dataset.span;
    box.querySelectorAll(".bt-ctl button").forEach(x => x.classList.toggle("on", x === b));
    render();
  });
  box.querySelector(`.bt-ctl button[data-span="0"]`).classList.add("on");
  det.addEventListener("toggle", render);
  document.getElementById("tl-d").addEventListener("toggle", render);
  window.addEventListener("resize", () => { if (det.open) render(); });
  // Drawn with the timeline (it re-renders as events come in, and every few seconds).
  const before = timeline.render.bind(timeline);
  timeline.render = () => { before(); render(); };
})();

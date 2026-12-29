// Locating devices from what the nodes hear (design/locating.md): a grid filter per device.
// Each device has a grid of cells over the nodes' area, holding how likely it is to be in each. Each second the
// grid is spread by how far the device could have moved, then multiplied by every node's evidence for that second:
//  - heard: its loudest reading (lopsided: a body can take 20 dB away, but nothing makes it much louder) and how
//    many were heard;
//  - missed: only what a node reports as missed. A node that says nothing about a device is no news, never a miss: how
//    often a device advertises changes, and what this page has been told of it can be old, so nothing is worked out
//    from it here.
// The same code runs in a worker for the live map and for replaying logs (op "step", op "replay"), or in the page
// itself where there are no workers.
"use strict";
const Locate = (() => {
  const DEF = {
    level: -65,    // dBm at 1 m (each tracker's own level is added: sack calibration, and in-game)
    exp: 2.5,      // path-loss exponent
    sigma: 5,      // dB: scatter on the strong side
    tail: 0.15,    // the weak side: this much likelihood, flat, down to tailDb below what's expected (a body)
    tailDb: 25,
    sens: -95,     // dBm: where an advert is heard half the time
    sensDb: 4,     // dB: how sharply that falls
    p0: 0.65,      // an advert's chance of being heard close by (60-70 % measured at 2 feet: the radio's other work, collisions)
    missN: 5, missS: 10,  // a node's misses push a device away only from this many since it last heard it, and this many seconds
    speed: 1,      // m/s: the spread each second for carried things: how fast older readings stop counting (design/locating.md)
    slow: 0.2,     // m/s: buttons' own adverts
    cell: 2, margin: 30, maxCells: 100, h: 1,  // grid: cell metres, margin round the nodes, most cells a side; heights
    mobileW: 0.5,  // a mobile node's readings count this much (its own place is uncertain)
    adaptTag: 7200, adaptOther: 180,  // s: how slowly a tracker's level follows its readings (iTags; the rest)
    nodeG: {},     // node id -> dB: a node's own offset (the field fit)
  };
  const DSTEP = 0.25;  // m: distance table step
  const COUNT = [1, 2, 3.5, 5];  // advert count codes (src/scan.c)
  const PEAK = [0, 0.56, 0.92, 1.16];  // the loudest of that many readings sits this many sigmas above a single one
  const ivMs = code => code ? 20 * Math.pow(1.03, code - 1) : 0;
  // An RSSI bin (src/scan.c, scan_rssi_bin) as dBm, its middle.
  const binDbm = b => b < 20 ? -(10.5 + 2 * b) : b < 57 ? -(50 + b - 20) : -(87.5 + 2 * (b - 57));

  function create() {
    let set = { ...DEF };
    let grid = null;  // {x0, y0, nx, ny, cell}
    const devs = new Map();  // key -> {key, kind, p: Float32Array, t, off, base, heardAt, seen: Map(node -> {t, dbm}), missed: Map(node -> t)}
    let nodeKey = "", dIdx = new Map(), dN = 0;  // node id -> Uint16Array of distance-table indexes per cell

    function setGrid(nodes) {
      if (!nodes.length) return false;
      const xs = nodes.map(n => n.x), ys = nodes.map(n => n.y);
      let x0 = Math.min(...xs) - set.margin, x1 = Math.max(...xs) + set.margin, y0 = Math.min(...ys) - set.margin, y1 = Math.max(...ys) + set.margin;
      const cell = Math.max(set.cell, (x1 - x0) / set.maxCells, (y1 - y0) / set.maxCells);
      const nx = Math.ceil((x1 - x0) / cell), ny = Math.ceil((y1 - y0) / cell);
      const g = { x0, y0, nx, ny, cell };
      // Kept unless the area has moved or grown by more than a cell (nodes settle a little all the time).
      if (!grid || Math.abs(g.x0 - grid.x0) > cell || Math.abs(g.y0 - grid.y0) > cell || g.nx !== grid.nx || g.ny !== grid.ny || g.cell !== grid.cell) {
        const old = grid;
        grid = g;
        for (const d of devs.values()) d.p = resample(d.p, old, g);
        nodeKey = "";
      }
      const key = nodes.map(n => `${n.id}:${n.x.toFixed(1)}:${n.y.toFixed(1)}`).join();
      if (key !== nodeKey) {
        nodeKey = key;
        dIdx = new Map();
        dN = Math.ceil(Math.hypot(grid.nx, grid.ny) * grid.cell / DSTEP) + 2;
        for (const n of nodes) {
          const a = new Uint16Array(grid.nx * grid.ny);
          for (let j = 0; j < grid.ny; j++) for (let i = 0; i < grid.nx; i++) {
            const x = grid.x0 + (i + 0.5) * grid.cell, y = grid.y0 + (j + 0.5) * grid.cell;
            a[j * grid.nx + i] = Math.min(dN - 1, Math.round(Math.hypot(x - n.x, y - n.y) / DSTEP));
          }
          dIdx.set(n.id, a);
        }
      }
      return true;
    }
    function resample(p, a, b) {
      const out = new Float32Array(b.nx * b.ny);
      if (!p || !a) { out.fill(1 / out.length); return out; }
      for (let j = 0; j < b.ny; j++) for (let i = 0; i < b.nx; i++) {
        const x = b.x0 + (i + 0.5) * b.cell, y = b.y0 + (j + 0.5) * b.cell;
        const ai = Math.floor((x - a.x0) / a.cell), aj = Math.floor((y - a.y0) / a.cell);
        out[j * b.nx + i] = ai >= 0 && aj >= 0 && ai < a.nx && aj < a.ny ? p[aj * a.nx + ai] + 1e-9 : 1e-9;
      }
      norm(out);
      return out;
    }
    function norm(p) {
      let s = 0;
      for (let k = 0; k < p.length; k++) s += p[k];
      if (!(s > 0) || !isFinite(s)) { p.fill(1 / p.length); return; }
      for (let k = 0; k < p.length; k++) p[k] /= s;
    }
    // Spread by a random walk of sd metres: passes of [a/4, 1 - a/2, a/4] (variance a/2 cells each), x then y.
    const tmp = { b: null };
    function blur(p, sd) {
      let v = (sd / grid.cell) ** 2 / 0.5;
      const { nx, ny } = grid;
      if (!tmp.b || tmp.b.length !== p.length) tmp.b = new Float32Array(p.length);
      const q = tmp.b;
      for (let pass = 0; v > 1e-3 && pass < 60; pass++) {
        const a = Math.min(1, v), e = a / 4, c = 1 - a / 2;
        v -= a;
        for (let j = 0; j < ny; j++) {
          const r = j * nx;
          for (let i = 0; i < nx; i++) q[r + i] = c * p[r + i] + e * (p[r + Math.max(0, i - 1)] + p[r + Math.min(nx - 1, i + 1)]);
        }
        for (let j = 0; j < ny; j++) {
          const r = j * nx, u = Math.max(0, j - 1) * nx, d = Math.min(ny - 1, j + 1) * nx;
          for (let i = 0; i < nx; i++) p[r + i] = c * q[r + i] + e * (q[u + i] + q[d + i]);
        }
      }
      const f = 1e-4 / p.length;  // never quite certain: a device that's somewhere else can still be found
      for (let k = 0; k < p.length; k++) p[k] = p[k] * (1 - 1e-4) + f;
    }
    const logRssi = z => {
      const s2 = 2 * set.sigma * set.sigma, g = -z * z / s2;
      if (z >= 0) return g;
      const t = Math.log(set.tail) - Math.max(0, -z - set.tailDb) ** 2 / s2;
      return Math.max(g, t);
    };
    const levelOf = (dv, node) => (dv.kind === 2 && typeof set.btnLevel === "number" ? set.btnLevel : set.level) + dv.base + dv.off + (set.nodeG[node] || 0);
    const mu = (L, d) => L - 10 * set.exp * Math.log10(Math.sqrt(d * d + set.h * set.h));
    const pHit = m => Math.min(1 - 1e-6, Math.max(1e-6, set.p0 / (1 + Math.exp(-(m - set.sens) / set.sensDb))));
    const tab = { a: null };
    // Multiplies the grid by one node's evidence: heard (dbm; k: the count code), or missed (dbm null; k: how many).
    function apply(dv, node, dbm, k, w) {
      const idx = dIdx.get(node);
      if (!idx) return;
      if (!tab.a || tab.a.length !== dN) tab.a = new Float32Array(dN);
      const L = levelOf(dv, node), t = tab.a;
      let top = -Infinity;
      const lr = new Float64Array(dN);
      for (let i = 0; i < dN; i++) {
        const u = mu(L, i * DSTEP), p = pHit(u);
        let v;
        if (dbm === null) v = k * Math.log(1 - p);
        else {
          // How many were heard, and the loudest given that it was heard at all (its density over
          // the chance of being above the receiver's limit: otherwise being heard would count twice).
          const kh = COUNT[k] || 1;
          v = logRssi(dbm - u - set.sigma * (PEAK[k] || 0)) - Math.log(p / set.p0) + kh * Math.log(p);
        }
        lr[i] = v * w;
        if (lr[i] > top) top = lr[i];
      }
      for (let i = 0; i < dN; i++) t[i] = Math.exp(lr[i] - top);
      const p = dv.p;
      for (let c = 0; c < p.length; c++) p[c] *= t[idx[c]];
    }
    function summary(dv, truth) {
      const { nx, ny, x0, y0, cell } = grid, p = dv.p;
      let best = 0, mx = 0, my = 0;
      for (let c = 0; c < p.length; c++) {
        if (p[c] > p[best]) best = c;
        const x = x0 + (c % nx + 0.5) * cell, y = y0 + (Math.floor(c / nx) + 0.5) * cell;
        mx += p[c] * x; my += p[c] * y;
      }
      let xx = 0, xy = 0, yy = 0;
      for (let c = 0; c < p.length; c++) {
        const dx = x0 + (c % nx + 0.5) * cell - mx, dy = y0 + (Math.floor(c / nx) + 0.5) * cell - my;
        xx += p[c] * dx * dx; xy += p[c] * dx * dy; yy += p[c] * dy * dy;
      }
      // The smallest areas holding 50 % and 90 %: cells loudest first.
      const s = Float32Array.from(p).sort().reverse();
      let acc = 0, t50 = 0, t90 = 0, n50 = 0;
      for (let k = 0; k < s.length; k++) {
        acc += s[k];
        if (!t50 && acc >= 0.5) { t50 = s[k]; n50 = k + 1; }
        if (acc >= 0.9) { t90 = s[k]; break; }
      }
      // The likeliest place, between cells: the middle of the chance within two cells of the likeliest cell.
      let lx = 0, ly = 0, lw = 0;
      const bi = best % nx, bj = Math.floor(best / nx);
      for (let j = Math.max(0, bj - 2); j <= Math.min(ny - 1, bj + 2); j++) for (let i = Math.max(0, bi - 2); i <= Math.min(nx - 1, bi + 2); i++) {
        const w = p[j * nx + i];
        lx += w * (x0 + (i + 0.5) * cell); ly += w * (y0 + (j + 0.5) * cell); lw += w;
      }
      const out = {
        key: dv.key, kind: dv.kind, x: lx / lw, y: ly / lw,
        mx, my, xx, xy, yy, r50: Math.sqrt(n50 * cell * cell / Math.PI), sd: Math.sqrt(xx + yy), off: dv.base + dv.off,
      };
      out.comps = comps(p, t50);
      // Shown at the middle of its main patch (steadier than the single likeliest cell, which can hop about inside
      // it), except a ring, whose middle is the node it's round.
      const c0 = out.comps[0];
      if (c0 && !c0.ring) { out.x = c0.x; out.y = c0.y; }
      if (truth) {
        const i = Math.floor((truth.x - x0) / cell), j = Math.floor((truth.y - y0) / cell);
        const pt = i >= 0 && j >= 0 && i < nx && j < ny ? p[j * nx + i] : 0;
        out.err = Math.hypot(out.x - truth.x, out.y - truth.y);
        out.errMean = Math.hypot(mx - truth.x, my - truth.y);
        out.in50 = pt >= t50; out.in90 = pt >= t90;
      }
      return out;
    }

    // The shape of the likely area (the cells holding the top 50 %): its separate patches, largest first, each with
    // its share of the chance, middle and spread; and whether the largest is a ring (its middle isn't in it: a
    // device heard by one node, somewhere round it). Two patches of similar size: two places it could be.
    const seen8 = { a: null };
    function comps(p, t50) {
      const { nx, ny, x0, y0, cell } = grid;
      if (!seen8.a || seen8.a.length !== p.length) seen8.a = new Uint8Array(p.length);
      const done = seen8.a;
      done.fill(0);
      const out = [], stack = [];
      for (let c0 = 0; c0 < p.length; c0++) {
        if (done[c0] || p[c0] < t50) continue;
        let m = 0, sx = 0, sy = 0, sxx = 0, sxy = 0, syy = 0;
        stack.push(c0); done[c0] = 1;
        while (stack.length) {
          const c = stack.pop(), i = c % nx, j = (c - i) / nx, w = p[c], x = x0 + (i + 0.5) * cell, y = y0 + (j + 0.5) * cell;
          m += w; sx += w * x; sy += w * y; sxx += w * x * x; sxy += w * x * y; syy += w * y * y;
          for (let dj = -1; dj <= 1; dj++) for (let di = -1; di <= 1; di++) {
            const a = i + di, b = j + dj;
            if (a < 0 || b < 0 || a >= nx || b >= ny) continue;
            const q = b * nx + a;
            if (!done[q] && p[q] >= t50) { done[q] = 1; stack.push(q); }
          }
        }
        const mx = sx / m, my = sy / m;
        out.push({ m, x: mx, y: my, xx: sxx / m - mx * mx, xy: sxy / m - mx * my, yy: syy / m - my * my });
      }
      out.sort((a, b) => b.m - a.m);
      const top = out.slice(0, 2);
      if (top.length) {
        const c = top[0], i = Math.floor((c.x - x0) / cell), j = Math.floor((c.y - y0) / cell);
        c.ring = i >= 0 && j >= 0 && i < nx && j < ny && p[j * nx + i] < t50;
      }
      return top;
    }

    // One second (or dt): nodes [{id, x, y, mobile}], obs [{node, cov (0-1, null: not known), period (s), heard:
    // [[key, dbm, count code, interval ms (not used), kind]], miss: [[key, adverts missed]]}], track [{key, kind, level}] (devices to keep,
    // with their sack level; others heard are added), sel (a key: its grid comes back too), truth (key -> {x, y}).
    function step(m) {
      if (m.set) set = { ...DEF, ...m.set };
      if (!setGrid(m.nodes || [])) return { devs: [], grid: null };
      const t = m.t, dt = Math.max(0.1, Math.min(10, m.dt || 1));
      // Every report, in the order it came: a node often has more than one in a step (they bunch up on a slow link).
      const reps = [], mob = new Set((m.nodes || []).filter(n => n.mobile).map(n => n.id));
      const want = new Map((m.track || []).map(d => [d.key, d]));
      for (const o of m.obs || []) {
        const h = new Map(), mm = new Map((o.miss || []).map(e => [e[0], e]));
        for (const e of o.heard) {
          h.set(e[0], e);
          if (m.only && !want.has(e[0])) continue;
          let dv = devs.get(e[0]);
          if (!dv) {
            // (A button's own advert: its node id is the address's last two bytes, and it never hears itself.)
            const self = e[4] === 2 ? parseInt(e[0].slice(12, 14) + e[0].slice(15), 16) : null;
            devs.set(e[0], dv = { key: e[0], kind: e[4] || 0, self, p: resample(null, null, grid), t, off: 0, base: 0, heardAt: t, seen: new Map(), missed: new Map(), quiet: new Map() });
          }
          dv.heardAt = t;
        }
        reps.push([o.node, h, mm]);
      }
      for (const [k, d] of want) { const dv = devs.get(k); if (dv) dv.base = d.level || 0; }
      const out = [];
      for (const dv of devs.values()) {
        if (t - dv.heardAt > 120000 || (m.only && !want.has(dv.key))) { devs.delete(dv.key); continue; }
        blur(dv.p, (dv.kind === 2 ? set.slow : set.speed) * dt);
        const heard = new Set();
        for (const [node, h, mm] of reps) {
          if (!dIdx.has(node) || node === dv.self) continue;
          const w = mob.has(node) ? set.mobileW : 1, e = h.get(dv.key);
          if (e) {
            dv.quiet.set(node, { n: 0, t });
            apply(dv, node, e[1], e[2], w);
            dv.seen.set(node, { t, dbm: e[1] }); heard.add(node);
          } else if (mm.has(dv.key)) {
            // Misses are common for reasons other than distance: none count until this node has reported missN of them
            // and missS seconds have passed, both since it last heard it (or first said it missed it).
            const m = mm.get(dv.key)[1];
            let q = dv.quiet.get(node);
            if (!q) dv.quiet.set(node, q = { n: 0, t });
            q.n += m;
            if (q.n >= set.missN && t - q.t >= set.missS * 1000) apply(dv, node, null, m, w);
            dv.missed.set(node, t);
          }
        }
        norm(dv.p);
        const s = summary(dv, m.truth && m.truth[dv.key]);
        // The tracker's level follows its readings slowly, where enough nodes hear it to tell level from distance.
        if (heard.size >= 3 && !m.noAdapt) {
          const tau = dv.kind === 1 ? set.adaptTag : set.adaptOther;
          for (const [node, h] of reps) {
            const e = h.get(dv.key), n = (m.nodes || []).find(q => q.id === node);
            if (!e || !n) continue;
            const r = Math.max(-6, Math.min(6, e[1] - mu(levelOf(dv, node), Math.hypot(s.x - n.x, s.y - n.y))));
            dv.off = Math.max(-10, Math.min(10, dv.off + r * dt / tau / heard.size));
          }
        }
        for (const [n, x] of dv.seen) if (t - x.t > 20000) dv.seen.delete(n);
        // Nodes whose latest word on it is a miss, in the last 10 s.
        for (const [n, x] of dv.missed) if (t - x > 10000 || (dv.seen.get(n) && dv.seen.get(n).t >= x)) dv.missed.delete(n);
        s.seen = [...dv.seen].map(([n, x]) => [n, x.dbm, t - x.t]);
        s.missed = [...dv.missed.keys()];
        s.heardAgo = t - dv.heardAt;
        out.push(s);
      }
      const r = { devs: out, grid: { ...grid } };
      if (m.sel && devs.has(m.sel)) r.selP = Float32Array.from(devs.get(m.sel).p);
      return r;
    }
    function reset() { devs.clear(); grid = null; nodeKey = ""; }
    return { step, reset };
  }

  // A whole log at once: steps [{t, dt, obs}] with fixed nodes; errors for the devices with a known place (truth).
  function replay(m, progress) {
    const e = create(), errs = [];
    let in50 = 0, in90 = 0, n = 0;
    const per = new Map();
    for (let k = 0; k < m.steps.length; k++) {
      const s = m.steps[k];
      const r = e.step({ set: m.set, nodes: m.nodes, obs: s.obs, t: s.t, dt: s.dt, truth: m.truth, track: m.track, only: true, noAdapt: true });
      for (const d of r.devs) {
        if (d.err === undefined || d.heardAgo > 30000) continue;
        errs.push(d.err); n++; in50 += d.in50; in90 += d.in90;
        const q = per.get(d.key) || { sum: 0, n: 0 };
        q.sum += d.err; q.n++; per.set(d.key, q);
      }
      if (progress && k % 50 === 0) progress(k / m.steps.length);
    }
    errs.sort((a, b) => a - b);
    const pc = f => errs.length ? errs[Math.min(errs.length - 1, Math.floor(f * errs.length))] : null;
    return { n, median: pc(0.5), p90: pc(0.9), mean: errs.length ? errs.reduce((a, b) => a + b, 0) / errs.length : null,
      in50: n ? in50 / n : null, in90: n ? in90 / n : null, per: [...per].map(([k, q]) => [k, q.sum / q.n]) };
  }

  return { DEF, create, replay, ivMs, binDbm, COUNT };
})();

// In a worker: one engine for the live map, and replays as asked.
if (typeof WorkerGlobalScope !== "undefined" && self instanceof WorkerGlobalScope) {
  const live = Locate.create();
  self.onmessage = e => {
    const m = e.data;
    if (m.op === "step") {
      const r = live.step(m);
      self.postMessage({ op: "step", id: m.id, ...r }, r.selP ? [r.selP.buffer] : []);
    } else if (m.op === "reset") live.reset();
    else if (m.op === "replay") {
      const r = Locate.replay(m, f => self.postMessage({ op: "progress", id: m.id, f }));
      self.postMessage({ op: "replay", id: m.id, r });
    }
  };
}

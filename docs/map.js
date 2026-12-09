// The map (design/map.md): where the nodes are, from their FTM ranges to each other, and roughly where the
// devices they hear are. Everything is worked out here, in metres east and north of the map's origin:
//  - the origin: a point on the earth that only this phone keeps (design/map.md, "Where the map is"); the nodes
//    hold their places as cm from it, so nothing in a button, the timeline or a log says where on earth they are;
//  - places: each node's place event (the latest): free, locked (at a place set from here), or mobile;
//  - ranges: the latest FTM distance each node measured to each other one (live, and asked for on connecting);
//  - the layout: springs, one per pair, pulled to the measured distance; locked nodes don't move, free ones
//    settle slowly (they're mostly stationary), mobile ones follow quickly. Distances alone can't tell a layout
//    from its mirror image or any turn of it, so it can be flipped and turned by hand, until locked nodes fix it;
//  - each node's own FTM offset (its radio's delays, often tens of metres), in its settings (kept in its NVS), taken
//    off every range it's in; worked out by Calibrate, with the nodes in a pile;
//  - devices: placed from the nodes that hear them, loud readings pulling them close, weak ones pushing them away,
//    stale ones counting less, and eased on the map, quickly when loud.
// The phone's location: shown (with which way it faces) whenever the browser already allows it, checked without
// asking; asked for only when a control that needs it is used (Satellite with nothing placed yet, Lock at my position).
"use strict";
const map = (() => {
  const PLACE_FREE = 0, PLACE_LOCKED = 1, PLACE_MOBILE = 2, HAS_POS = 1, CAN_FTM = 2;
  const M_PER_DEG = 111320;
  const RANGE_FRESH_MS = 20 * 60e3, MOBILE_FRESH_MS = 60e3;
  // The origin: a game field's point within FIELD_KM of it (the first field without a location), otherwise a point
  // on a ORIGIN_STEP-degree grid (about 220 m) worked out from the phone's location and the nodes' places. Kept
  // ORIGIN_KEEP_MS from when it was set, then worked out again on connecting to a button.
  const FIELDS = [{ name: "the field", lat: -33.722, lon: 150.894 }];
  const ORIGIN_STEP = 0.002, FIELD_KM = 5, ORIGIN_KEEP_MS = 4 * 3600e3;
  const XY = 4;  // place flags: the position is cm from the origin (PLACE_XY, src/ftm.h)
  const TILE = "https://server.arcgisonline.com/ArcGIS/rest/services/World_Imagery/MapServer/tile/";
  const KIND_COL = ["#999", "#e33", "#fff", "#4af", "#4af", "#4af", "#4af", "#bbb"];
  const ls = (k, d) => { try { const v = localStorage.getItem(k); return v === null ? d : JSON.parse(v); } catch { return d; } };
  const lsSet = (k, v) => { try { localStorage.setItem(k, JSON.stringify(v)); } catch {} };

  const ranges = new Map();  // "a>b" -> {a, b, cm (null: no answer), spread (m), t}
  const pos = new Map();     // node id -> {x, y} (the layout, metres)
  let origin = ls("mapOrigin", null);  // {lat, lon, at (Date.now() it was set), how}
  let view = { cx: 0, cy: 0, scale: 4, fit: true };  // scale: pixels per metre
  let sat = ls("mapSat", false), offsetM = ls("mapOffset", 0), sel = null;
  let me = null, heading = null, watchId = null, perm = "unknown";  // this phone: {lat, lon, acc}, degrees from north
  const el = id => document.getElementById(id);
  const svg = () => el("map-svg");

  // ---- data in ----------------------------------------------------------------------------
  function places() {
    const out = new Map();
    for (const [o, list] of timeline.ev) {
      for (let i = list.length - 1; i >= 0; i--) {
        const e = list[i];
        if (e.type !== EV.PLACE || e.d.length < 16) continue;
        const d = new DataView(e.d.buffer, e.d.byteOffset, e.d.byteLength);
        // (A position without the XY flag is a latitude and longitude from before the origin: not used.)
        const f = d.getUint8(1), has = (f & HAS_POS) && (f & XY);
        out.set(o, { mode: d.getUint8(0), flags: has ? f : f & ~HAS_POS, pos: has ? { x: d.getInt32(2, true) / 100, y: d.getInt32(6, true) / 100 } : null });
        break;
      }
    }
    return out;
  }
  function putRange(a, b, cm, spread, t) {
    ranges.set(`${a}>${b}`, { a, b, cm: cm === 0xffff ? null : cm, spread: spread * 0.05, t });
  }
  // A range item (scan.h, SCAN_KIND_RANGES) in a scan frame: u16 node, u16 cm, u8 spread (5 cm), from the origin.
  function onRangeItem(origin, dv, o, end, age) {
    const t = performance.now() - age;
    for (let p = o; p + 5 <= end; p += 5) putRange(origin, dv.getUint16(p, true), dv.getUint16(p + 2, true), dv.getUint8(p + 4), t);
  }
  // The ranges a button has kept (asked for on connecting): u16 from, u16 to, u16 cm, u8 spread, u16 age s.
  function onRanges(dv) {
    const now = performance.now();
    for (let p = 6; p + 9 <= dv.byteLength; p += 9) {
      const a = dv.getUint16(p, true), b = dv.getUint16(p + 2, true), t = now - dv.getUint16(p + 7, true) * 1000;
      const had = ranges.get(`${a}>${b}`);
      if (!had || had.t < t) putRange(a, b, dv.getUint16(p + 4, true), dv.getUint8(p + 6), t);
    }
  }
  function askRanges(link) {
    const [f] = frame(F_RANGEREQ, 0);
    link.write(f).catch(() => {});
  }

  // ---- the frame: metres east and north of the origin <-> lat/lon (only for the satellite view and this phone) ----
  const frameRef = () => origin || FIELDS[0];
  const toXY = (lat, lon) => {
    const r = frameRef();
    return { x: (lon - r.lon) * M_PER_DEG * Math.cos(r.lat * Math.PI / 180), y: (lat - r.lat) * M_PER_DEG };
  };
  const toLL = (x, y) => {
    const r = frameRef();
    return { lat: r.lat + y / M_PER_DEG, lon: r.lon + x / (M_PER_DEG * Math.cos(r.lat * Math.PI / 180)) };
  };

  // Each node's own FTM offset (metres), from its settings (config_t.ftm_offset_cm, kept in its NVS).
  const ftmOff = id => { const b = buttons.get(id); return b && b.cfg ? b.cfg.ftmOffset || 0 : 0; };

  // ---- the layout ---------------------------------------------------------------------------
  function nodes(pl) {
    const ids = new Set();
    for (const b of buttons.values()) if (b.live()) ids.add(b.id);
    for (const [id, p] of pl) if (p.mode === PLACE_LOCKED && p.flags & HAS_POS) ids.add(id);
    return [...ids].sort((a, b) => a - b);
  }
  // The origin, worked out: a field's point if the phone is near one (or has no location); otherwise the grid point
  // that puts the nodes' middle nearest the phone (so everyone near the nodes gets the same one, wherever the grid
  // lines fall), or the phone's own grid point with no nodes placed.
  const snap = v => Math.round(v / ORIGIN_STEP) * ORIGIN_STEP;
  const kmBetween = (a, b) => Math.hypot((a.lat - b.lat) * 111.32, (a.lon - b.lon) * 111.32 * Math.cos(a.lat * Math.PI / 180));
  function originFor(phone, pl) {
    if (!phone) return { ...FIELDS[0], how: "field (no location)" };
    const f = FIELDS.find(x => kmBetween(phone, x) < FIELD_KM);
    if (f) return { lat: f.lat, lon: f.lon, how: f.name };
    const ps = [...pl.values()].filter(p => p.pos).map(p => p.pos);
    const c = ps.length ? { x: ps.reduce((a, p) => a + p.x, 0) / ps.length, y: ps.reduce((a, p) => a + p.y, 0) / ps.length } : { x: 0, y: 0 };
    const lat = phone.lat - c.y / M_PER_DEG, lon = phone.lon - c.x / (M_PER_DEG * Math.cos(phone.lat * Math.PI / 180));
    return { lat: +snap(lat).toFixed(3), lon: +snap(lon).toFixed(3), how: ps.length ? "from your location and the nodes" : "from your location" };
  }
  function setOrigin(o) {
    origin = { lat: o.lat, lon: o.lon, how: o.how, at: Date.now() };
    lsSet("mapOrigin", origin);
    view.fit = true;
    render();
  }
  // Due (none yet, or older than ORIGIN_KEEP_MS): worked out again once connected to a button and its places are in
  // (or 10 s on), with the location only if the browser already allows it (never asking).
  let originBusy = false, connectedAt = 0;
  function checkOrigin(pl) {
    const up = typeof net !== "undefined" && net.up().length > 0;
    if (!up) { connectedAt = 0; return; }
    if (!connectedAt) connectedAt = performance.now();
    if (originBusy || (origin && Date.now() - origin.at < ORIGIN_KEEP_MS)) return;
    if (![...pl.values()].some(p => p.pos) && performance.now() - connectedAt < 10000) return;
    originBusy = true;
    const done = phone => { originBusy = false; setOrigin(originFor(phone, places())); };
    if (perm === "granted" && navigator.geolocation)
      navigator.geolocation.getCurrentPosition(p => done({ lat: p.coords.latitude, lon: p.coords.longitude }), () => done(null), { timeout: 15000, maximumAge: 60000 });
    else done(null);
  }
  function stepOrigin(dlat, dlon) {
    const o = frameRef();
    setOrigin({ lat: +(o.lat + dlat * ORIGIN_STEP).toFixed(3), lon: +(o.lon + dlon * ORIGIN_STEP).toFixed(3), how: "moved by hand" });
  }
  async function originFromHere() {
    try {
      const c = await askLocation();
      setOrigin(originFor({ lat: c.latitude, lon: c.longitude }, places()));
    } catch (e) { alert("No location: " + e.message); }
  }
  // Pairs with a measured distance (both ways averaged), metres.
  function edges(ids, pl) {
    const now = performance.now(), have = new Set(ids), by = new Map();
    for (const r of ranges.values()) {
      if (r.cm === null || !have.has(r.a) || !have.has(r.b)) continue;
      const mobile = [r.a, r.b].some(id => (pl.get(id) || {}).mode === PLACE_MOBILE);
      if (now - r.t > (mobile ? MOBILE_FRESH_MS : RANGE_FRESH_MS)) continue;
      const k = r.a < r.b ? `${r.a}-${r.b}` : `${r.b}-${r.a}`;
      const e = by.get(k) || { i: Math.min(r.a, r.b), j: Math.max(r.a, r.b), sum: 0, n: 0, spread: 0 };
      e.sum += r.cm / 100; e.n++; e.spread = Math.max(e.spread, r.spread);
      by.set(k, e);
    }
    const off = ftmOff;
    return [...by.values()].map(e => ({ ...e, d: Math.max(0.5, e.sum / e.n - off(e.i) - off(e.j) - offsetM) }));
  }
  // The layout is solved in `sol` (each node where its measured distances say), and shown in `pos`, which follows
  // it: free nodes slowly (they're mostly stationary: one odd round shouldn't throw them about), mobile ones fast.
  // Solving: each node in turn moves to where its neighbours, at their measured distances, put it on average
  // (stress majorization, one node at a time: it only ever lowers the total error). It can fold into a wrong
  // shape from a bad start, so new nodes, or a layout that's well off, start again from classical MDS (the shape
  // that best fits all the distances at once, missing pairs filled in by the shortest way round), turned and
  // mirrored to match what's shown (or the locked nodes), so turns and flips by hand stay.
  const sol = new Map();
  const heldAt = new Map();  // id -> {x, y, until}: a locked node dragged to here
  let lastInit = 0;
  function mds(ids, es) {
    const n = ids.length, ix = new Map(ids.map((id, k) => [id, k])), D = ids.map(() => ids.map(() => Infinity));
    ids.forEach((_, k) => D[k][k] = 0);
    for (const e of es) { const i = ix.get(e.i), j = ix.get(e.j); D[i][j] = D[j][i] = e.d; }
    for (let k = 0; k < n; k++) for (let i = 0; i < n; i++) for (let j = 0; j < n; j++)
      if (D[i][k] + D[k][j] < D[i][j]) D[i][j] = D[i][k] + D[k][j];
    const far = Math.max(10, ...D.flat().filter(isFinite)) * 1.5;
    const D2 = D.map(r => r.map(v => (isFinite(v) ? v : far) ** 2));
    const rm = D2.map(r => r.reduce((s, v) => s + v, 0) / n), am = rm.reduce((s, v) => s + v, 0) / n;
    const B = D2.map((r, i) => r.map((v, j) => -0.5 * (v - rm[i] - rm[j] + am)));
    const eig = skip => {  // power iteration, the largest eigenvector orthogonal to skip
      let v = ids.map(() => Math.random() - 0.5), l = 0;
      for (let it = 0; it < 100; it++) {
        if (skip) { const d = v.reduce((s, x, i) => s + x * skip[i], 0); v = v.map((x, i) => x - d * skip[i]); }
        const w = B.map(r => r.reduce((s, x, j) => s + x * v[j], 0));
        l = Math.hypot(...w) || 1;
        v = w.map(x => x / l);
      }
      return { v, l };
    };
    const a = eig(null), b = eig(a.v);
    return new Map(ids.map((id, k) => [id, { x: a.v[k] * Math.sqrt(a.l), y: b.v[k] * Math.sqrt(b.l) }]));
  }
  // Moves (turn, mirror, shift) the points p to best match the targets t, over the ids both have.
  function align(p, t, ids) {
    const both = ids.filter(id => p.has(id) && t.has(id));
    if (!both.length) return;
    const c = (m) => both.reduce((s, id) => ({ x: s.x + m.get(id).x / both.length, y: s.y + m.get(id).y / both.length }), { x: 0, y: 0 });
    const cp = c(p), ct = c(t);
    let best = null;
    for (const mir of [1, -1]) {
      let sxx = 0, sxy = 0;
      for (const id of both) {
        const a = p.get(id), b = t.get(id), ax = (a.x - cp.x) * mir, ay = a.y - cp.y, bx = b.x - ct.x, by = b.y - ct.y;
        sxx += ax * bx + ay * by; sxy += ax * by - ay * bx;
      }
      const th = both.length > 1 ? Math.atan2(sxy, sxx) : 0, co = Math.cos(th), si = Math.sin(th);
      let err = 0;
      const out = new Map();
      for (const [id, a] of p) {
        const ax = (a.x - cp.x) * mir, ay = a.y - cp.y;
        out.set(id, { x: ct.x + ax * co - ay * si, y: ct.y + ax * si + ay * co });
      }
      for (const id of both) err += Math.hypot(out.get(id).x - t.get(id).x, out.get(id).y - t.get(id).y);
      if (!best || err < best.err) best = { err, out };
    }
    for (const [id, q] of best.out) p.set(id, q);
  }
  function stress(es) {
    let e = 0;
    for (const r of es) { const a = sol.get(r.i), b = sol.get(r.j); e += Math.abs(Math.hypot(a.x - b.x, a.y - b.y) - r.d); }
    return es.length ? e / es.length : 0;
  }
  function solve(ids, pl, es) {
    const lockAt = new Map();
    for (const id of ids) {
      const p = pl.get(id), hint = p && p.pos ? { ...p.pos } : null;
      if (hint) {
        if (p.mode === PLACE_LOCKED) lockAt.set(id, hint);
        else if (!sol.has(id)) sol.set(id, { ...hint });
      }
    }
    for (const id of [...sol.keys()]) if (!ids.includes(id)) sol.delete(id);
    // A locked node being dragged (or just dropped, until its new place comes back as an event) is held where the
    // finger has it, and everything else fits round it.
    for (const [id, q] of heldAt) {
      if (performance.now() > q.until) heldAt.delete(id);
      else if (lockAt.has(id)) lockAt.set(id, { x: q.x, y: q.y });
    }
    for (const [id, q] of lockAt) sol.set(id, { ...q });
    // A mobile node is placed from the others, but doesn't move them: it's expected to move, and its ranges (taken
    // while it moves, often with someone carrying it in the way) mustn't make the rest wander after it.
    const mob = id => (pl.get(id) || {}).mode === PLACE_MOBILE;
    const still = es.filter(e => !mob(e.i) && !mob(e.j));
    const now = performance.now(), missing = ids.some(id => !sol.has(id));
    if ((missing || (stress(still) > 3 && now - lastInit > 10000)) && es.length) {
      lastInit = now;
      const m = mds(ids, es);
      const target = lockAt.size >= 2 ? lockAt : new Map([...sol, ...lockAt]);
      align(m, target, ids);
      for (const id of ids) if (!lockAt.has(id)) sol.set(id, m.get(id));
    }
    ids.forEach((id, k) => {
      if (!sol.has(id)) sol.set(id, { x: Math.cos(k * 2.4) * (10 + 3 * k), y: Math.sin(k * 2.4) * (10 + 3 * k) });
    });
    for (const [id, q] of lockAt) sol.set(id, { ...q });
    const nb = new Map(ids.map(id => [id, []]));
    for (const e of es) {
      if (mob(e.i) || !mob(e.j)) nb.get(e.i).push([e.j, e]);
      if (mob(e.j) || !mob(e.i)) nb.get(e.j).push([e.i, e]);
    }
    for (let it = 0; it < 30; it++) {
      for (const id of ids) {
        if (lockAt.has(id) || !nb.get(id).length) continue;
        const p = sol.get(id);
        let x = 0, y = 0, ws = 0;
        for (const [o, e] of nb.get(id)) {
          const q = sol.get(o), dx = p.x - q.x, dy = p.y - q.y, len = Math.hypot(dx, dy) || 0.01, w = 1 / (1 + e.spread * e.spread);
          x += w * (q.x + e.d * dx / len); y += w * (q.y + e.d * dy / len); ws += w;
        }
        sol.set(id, { x: x / ws, y: y / ws });
      }
    }
    for (const id of ids) {
      const t = sol.get(id), m = (pl.get(id) || {}).mode, k = m === PLACE_LOCKED || !pos.has(id) ? 1 : m === PLACE_MOBILE ? 0.8 : 0.25;
      const p = pos.get(id) || t;
      pos.set(id, { x: p.x + (t.x - p.x) * k, y: p.y + (t.y - p.y) * k });
    }
  }
  // Turn or mirror what isn't locked, about the middle of the locked nodes (or of everything).
  function transform(fn) {
    const pl = places(), ids = nodes(pl), fixed = ids.filter(id => (pl.get(id) || {}).mode === PLACE_LOCKED && pos.has(id));
    const about = (fixed.length ? fixed : ids).filter(id => pos.has(id)).map(id => pos.get(id));
    if (!about.length) return;
    const c = { x: about.reduce((s, p) => s + p.x, 0) / about.length, y: about.reduce((s, p) => s + p.y, 0) / about.length };
    for (const id of ids) {
      if (fixed.includes(id) || !pos.has(id)) continue;
      for (const m of [pos, sol]) {
        if (!m.has(id)) continue;
        const p = m.get(id), q = fn(p.x - c.x, p.y - c.y);
        m.set(id, { x: c.x + q.x, y: c.y + q.y });
      }
    }
    render();
  }

  // ---- devices -------------------------------------------------------------------------------
  // Where each device is, from the nodes that hear it: each reading says roughly how far (a path-loss guess), and
  // the device goes where those distances fit best (as the nodes' own layout, starting from where it was), each
  // weighted by how loud (amplitude: a loud reading only happens close by, so it pins the device near that node,
  // while a weak one, which could be far or blocked, mostly just keeps it from sitting on top of that node) and how
  // fresh (a button resends a value at least every 10 s while it hears the device; older than that, it has missed
  // adverts, and the reading fades out over a few seconds until "gone" at 15 s).
  // Shown easing towards that: in about half a second when the loudest reading is strong, a few seconds when weak.
  const DEV_1M_DBM = -65, DEV_EXP = 2.5;          // path loss: dBm at 1 m, exponent
  const DEV_FRESH_MS = 12000, DEV_FADE_MS = 6000;  // full weight while resent on time; then fading
  const devShow = new Map();  // key -> {x, y, t (shown, as of t), sx, sy (solved)}
  const devDist = dbm => Math.min(80, Math.max(0.5, Math.pow(10, (DEV_1M_DBM - dbm) / (10 * DEV_EXP))));
  const devFresh = age => age < DEV_FRESH_MS ? 1 : Math.exp(-(age - DEV_FRESH_MS) / DEV_FADE_MS);
  function devicePlaces() {
    const out = [], now = performance.now(), keep = new Set();
    for (const r of devices.rows()) {
      if (!r.live) continue;
      const rd = [];
      let best = null;
      for (const s of r.seen) {
        const p = pos.get(s.origin);
        if (!p || s.dbm === null || s.age > 60e3) continue;
        const f = devFresh(s.age);
        rd.push({ p, r: devDist(s.dbm), w: Math.pow(10, s.dbm / 20) * f, f, dbm: s.dbm });
        if (!best || s.dbm > best.dbm) best = s;
      }
      if (!rd.length) continue;
      keep.add(r.key);
      const ws = rd.reduce((a, q) => a + q.w, 0);
      const had = devShow.get(r.key);
      let x, y;
      if (had) { x = had.sx; y = had.sy; }
      else {  // new: the weighted middle, nudged off the node (a direction from its key) so it has one to move in
        x = rd.reduce((a, q) => a + q.w * q.p.x, 0) / ws; y = rd.reduce((a, q) => a + q.w * q.p.y, 0) / ws;
        let h = 0; for (const c of r.key) h = (h * 31 + c.charCodeAt(0)) | 0;
        x += Math.cos(h) * 0.5; y += Math.sin(h) * 0.5;
      }
      for (let it = 0; it < 10; it++) {
        let nx = 0, ny = 0;
        for (const q of rd) {
          const dx = x - q.p.x, dy = y - q.p.y, len = Math.hypot(dx, dy) || 0.01;
          nx += q.w * (q.p.x + q.r * dx / len); ny += q.w * (q.p.y + q.r * dy / len);
        }
        x = nx / ws; y = ny / ws;
      }
      const lead = rd.reduce((a, q) => q.w > a.w ? q : a);
      const tau = (0.4 + 2.1 * Math.min(1, Math.max(0, (-60 - lead.dbm) / 30))) / Math.max(0.1, lead.f);  // s
      let show;
      if (!had) show = { x, y };
      else {
        const k = 1 - Math.exp(-Math.min(2000, now - had.t) / 1000 / tau);
        show = { x: had.x + (x - had.x) * k, y: had.y + (y - had.y) * k };
      }
      devShow.set(r.key, { ...show, t: now, sx: x, sy: y });
      out.push({ key: r.key, kind: r.info === null ? 0 : r.info >> 2, x: show.x, y: show.y, best });
    }
    for (const k of [...devShow.keys()]) if (!keep.has(k)) devShow.delete(k);
    return out;
  }

  // ---- calibrating: all the nodes in a pile --------------------------------------------------------
  // Every node's radio adds its own delay to every range it's in, so a pair reads about (true distance + its offset
  // + the other's). With every node in a pile, the true distances are all about the same (PILE_M), and each pair
  // gives a sum of two offsets: least squares over all the pairs gives each node's (3 or more nodes; two just
  // split it evenly). Ranges are raw from the nodes; each offset is kept in that node's settings (NVS), so every
  // page uses them.
  const PILE_M = 0.5, TURN_MS = 2000;  // (TURN_MS: the firmware's turn, src/ftm.c SESSION_MS)
  let cal = null;  // {since, until}
  function calibrate() {
    if (net.now() === null) return alert("Not connected to any button.");
    const pl = places(), n = nodes(pl).filter(id => (pl.get(id) || {}).flags & CAN_FTM).length;
    if (n < 2) return alert("Calibrating needs at least two nodes that range (three or more to tell their offsets apart).");
    if (!confirm(`Calibrate the ${n} nodes: are they all in a pile, within about a metre of each other? ` +
      `They'll range each other (about ${Math.round((3000 + n * (n - 1) / 2 * TURN_MS) / 1000)} s), and then each one's offset is set.`)) return;
    rangeNow();
    cal = { since: performance.now(), until: performance.now() + 3000 + n * (n - 1) / 2 * TURN_MS + 4000 };
  }
  function calFinish() {
    const by = new Map();
    for (const r of ranges.values()) {
      if (r.cm === null || r.t < cal.since) continue;
      const k = r.a < r.b ? `${r.a}-${r.b}` : `${r.b}-${r.a}`, e = by.get(k) || { i: Math.min(r.a, r.b), j: Math.max(r.a, r.b), sum: 0, n: 0 };
      e.sum += r.cm / 100; e.n++; by.set(k, e);
    }
    cal = null;
    const es = [...by.values()].map(e => ({ i: e.i, j: e.j, y: e.sum / e.n - PILE_M }));
    if (!es.length) return alert("No ranges came back: nothing set. Are they on, with ranging on in their settings?");
    const ids = [...new Set(es.flatMap(e => [e.i, e.j]))].sort((a, b) => a - b), ix = new Map(ids.map((id, k) => [id, k])), n = ids.length;
    // Normal equations (each pair: b_i + b_j = y), with a little ridge so two nodes (or a split pile) still solve.
    const M = ids.map(() => ids.map(() => 0)), v = ids.map(() => 0);
    for (const e of es) {
      const i = ix.get(e.i), j = ix.get(e.j);
      M[i][i]++; M[j][j]++; M[i][j]++; M[j][i]++; v[i] += e.y; v[j] += e.y;
    }
    for (let i = 0; i < n; i++) M[i][i] += 0.01;
    for (let c = 0; c < n; c++) {  // Gaussian elimination (symmetric positive definite: no pivoting needed)
      for (let r = c + 1; r < n; r++) {
        const f = M[r][c] / M[c][c];
        for (let k = c; k < n; k++) M[r][k] -= f * M[c][k];
        v[r] -= f * v[c];
      }
    }
    const b = ids.map(() => 0);
    for (let r = n - 1; r >= 0; r--) { let s = v[r]; for (let k = r + 1; k < n; k++) s -= M[r][k] * b[k]; b[r] = s / M[r][r]; }
    const resid = es.map(e => Math.abs(b[ix.get(e.i)] + b[ix.get(e.j)] - e.y)), worst = Math.max(...resid);
    const name = id => { const bb = buttons.get(id); return bb ? bb.label() : hex4(id); };
    const list = ids.map((id, k) => `${name(id)} ${b[k].toFixed(1)} m`).join(", ");
    if (!confirm(`From ${es.length} pair(s): ${list}. ` + (n < 3 ? "Two nodes: split evenly between them. " : "") +
      `Worst pair off by ${worst.toFixed(1)} m after this${worst > 2 ? " (one may not have been in the pile)" : ""}. Set them?`)) return;
    ids.forEach((id, k) => net.command(id, CMD_KIND_OP, cmd(OP.FTM_OFFSET, ["i16", Math.round(Math.max(-327, Math.min(327, b[k])) * 100)])));
  }

  // ---- drawing ---------------------------------------------------------------------------------
  let W = 300, H = 300;
  const sx = x => (x - view.cx) * view.scale + W / 2, sy = y => (view.cy - y) * view.scale + H / 2;
  const mx = px => (px - W / 2) / view.scale + view.cx, my = py => view.cy - (py - H / 2) / view.scale;
  function fit(ids) {
    const ps = ids.map(id => pos.get(id)).filter(Boolean);
    if (!ps.length) return;
    const xs = ps.map(p => p.x), ys = ps.map(p => p.y);
    view.cx = (Math.min(...xs) + Math.max(...xs)) / 2;
    view.cy = (Math.min(...ys) + Math.max(...ys)) / 2;
    const span = Math.max(20, Math.max(...xs) - Math.min(...xs), Math.max(...ys) - Math.min(...ys));
    view.scale = Math.min(W, H) * 0.8 / span;
  }
  function tiles() {
    if (!sat) return "";
    const r = frameRef(), lat0 = r.lat * Math.PI / 180;
    const z = Math.max(1, Math.min(19, Math.round(Math.log2(156543.03 * Math.cos(lat0) * view.scale))));
    const n = 2 ** z, tx = lon => (lon + 180) / 360 * n;
    const ty = lat => (1 - Math.log(Math.tan(lat * Math.PI / 180) + 1 / Math.cos(lat * Math.PI / 180)) / Math.PI) / 2 * n;
    const lonOf = x => x / n * 360 - 180, latOf = y => Math.atan(Math.sinh(Math.PI * (1 - 2 * y / n))) * 180 / Math.PI;
    const a = toLL(mx(0), my(0)), b = toLL(mx(W), my(H));
    const x0 = Math.floor(tx(a.lon)), x1 = Math.floor(tx(b.lon)), y0 = Math.floor(ty(a.lat)), y1 = Math.floor(ty(b.lat));
    if ((x1 - x0 + 1) * (y1 - y0 + 1) > 60) return "";
    let s = "";
    for (let x = x0; x <= x1; x++) for (let y = y0; y <= y1; y++) {
      const p = toXY(latOf(y), lonOf(x)), q = toXY(latOf(y + 1), lonOf(x + 1));
      s += `<image href="${TILE}${z}/${y}/${x}" x="${sx(p.x)}" y="${sy(p.y)}" width="${sx(q.x) - sx(p.x) + 0.5}" height="${sy(q.y) - sy(p.y) + 0.5}" preserveAspectRatio="none"/>`;
    }
    return s;
  }
  function render() {
    const s = svg();
    if (!s || !el("map-d").open) return;
    W = s.clientWidth || 300; H = s.clientHeight || 300;
    const pl = places();
    checkOrigin(pl);
    const ids = nodes(pl), es = edges(ids, pl);
    solve(ids, pl, es);
    if (view.fit) fit(ids);
    const name = id => { const b = buttons.get(id); return b ? b.label() : hex4(id); };
    let out = tiles();
    // Scale bar: 10, 20, 50 or 100 m, whichever is about 80 px.
    const bar = [5, 10, 20, 50, 100, 200, 500].find(m => m * view.scale > 60) || 500;
    out += `<g class="mbar"><line x1="10" y1="${H - 12}" x2="${10 + bar * view.scale}" y2="${H - 12}"/><text x="10" y="${H - 18}">${bar} m</text></g>`;
    for (const e of es) {
      const a = pos.get(e.i), b = pos.get(e.j), err = Math.abs(Math.hypot(a.x - b.x, a.y - b.y) - e.d);
      out += `<line class="mrange${err > 3 ? " bad" : ""}" x1="${sx(a.x)}" y1="${sy(a.y)}" x2="${sx(b.x)}" y2="${sy(b.y)}"><title>${escHtml(name(e.i))}–${escHtml(name(e.j))}: ${e.d.toFixed(1)} m measured, ${err.toFixed(1)} m off</title></line>`;
    }
    const kinds = el("map-dev").value;
    if (kinds !== "none") for (const d of devicePlaces()) {
      if (kinds === "itag" && d.kind !== 1) continue;
      const big = d.kind === 1;
      out += `<circle class="mdev" cx="${sx(d.x)}" cy="${sy(d.y)}" r="${big ? 5 : 3}" fill="${KIND_COL[d.kind] || "#999"}"><title>${DEV_KIND[d.kind] || "?"} ${d.key}: ${d.best.dbm} dBm at ${escHtml(name(d.best.origin))}</title></circle>`;
      if (big) out += `<text class="mdevl" x="${sx(d.x) + 7}" y="${sy(d.y) + 4}">${d.key.slice(-5)}</text>`;
    }
    for (const id of ids) {
      const p = pos.get(id), q = pl.get(id) || { mode: PLACE_FREE, flags: 0 }, x = sx(p.x), y = sy(p.y);
      // Filled with its owner's colour (as its own settings have them), light grey uncaptured, dark not heard from.
      const b = buttons.get(id), st = b && b.live() && b.cfg ? b.state : null;
      const fill = !st ? "#555" : st.won ? b.cfg.colour[st.winner] : st.owner >= 0 ? b.cfg.colour[st.owner] : "#ddd";
      const f = `style="fill:${fill}"`;
      const shape = q.mode === PLACE_LOCKED ? `<rect x="${x - 7}" y="${y - 7}" width="14" height="14" ${f}/>`
        : q.mode === PLACE_MOBILE ? `<path d="M${x} ${y - 9}L${x + 9} ${y}L${x} ${y + 9}L${x - 9} ${y}Z" ${f}/>` : `<circle cx="${x}" cy="${y}" r="8" ${f}/>`;
      // Being held (taking it): a ring filling clockwise in the colour of the team taking it, as in the overview.
      let ring = "";
      if (st && st.held && st.holdStage === 0 && !st.won && !st.gamePaused && st.target >= 0) {
        const fr = Math.min(1, st.heldMs / b.cfg.holdMs), c = 2 * Math.PI * 13;
        ring = `<circle class="mring" cx="${x}" cy="${y}" r="13"/><circle class="mring" cx="${x}" cy="${y}" r="13" transform="rotate(-90 ${x} ${y})"
          style="stroke:${b.cfg.colour[st.target]}" stroke-dasharray="${(fr * c).toFixed(1)} ${c.toFixed(1)}"/>`;
      }
      out += `<g class="mnode${id === sel ? " sel" : ""}${q.flags & CAN_FTM ? "" : " noftm"}" data-id="${id}"><circle class="mhit" cx="${x}" cy="${y}" r="20"/>${ring}${shape}<text x="${x + 11}" y="${y + 4}">${escHtml(name(id))}</text></g>`;
    }
    // This phone: a blue dot, its accuracy, and which way it faces.
    if (me) {
      const p = toXY(me.lat, me.lon), x = sx(p.x), y = sy(p.y), acc = Math.max(0, me.acc * view.scale);
      out += `<g class="mme">${acc > 10 ? `<circle class="macc" cx="${x}" cy="${y}" r="${acc}"/>` : ""}`;
      if (heading !== null) {
        const a = heading * Math.PI / 180, w = 0.45, r = 30, pt = t => `${x + r * Math.sin(t)} ${y - r * Math.cos(t)}`;
        out += `<path class="mcone" d="M${x} ${y}L${pt(a - w)}A${r} ${r} 0 0 1 ${pt(a + w)}Z"/>`;
      }
      out += `<circle class="mdot" cx="${x}" cy="${y}" r="6"><title>You (to about ${Math.round(me.acc)} m)</title></circle></g>`;
    }
    s.innerHTML = out;
    if (cal && performance.now() > cal.until) calFinish();
    el("map-count").textContent = cal ? `calibrating: ${Math.max(0, Math.ceil((cal.until - performance.now()) / 1000))} s`
      : ids.length ? `${ids.length} nodes, ${es.length} ranges` : "";
    el("map-sat").textContent = sat ? "Satellite: on" : "Satellite: off";
    const o = frameRef(), ot = `Origin ${o.lat.toFixed(3)}, ${o.lon.toFixed(3)} (${origin ? origin.how : "field: not set yet"})`;
    if (el("map-origin").textContent !== ot) el("map-origin").textContent = ot;
    renderSel(pl);
  }
  function renderSel(pl) {
    const box = el("map-sel");
    if (sel === null) { box.innerHTML = '<span class="note">Tap a node for its place. Drag one to move it: the layout carries on from there.</span>'; return; }
    const b = buttons.get(sel), q = pl.get(sel) || { mode: PLACE_FREE, flags: 0 };
    const rs = [...ranges.values()].filter(r => r.a === sel || r.b === sel).sort((a, c) => c.t - a.t).slice(0, 8)
      .map(r => { const o = r.a === sel ? r.b : r.a, ob = buttons.get(o); return `${escHtml(ob ? ob.label() : hex4(o))} ${r.cm === null ? "no answer" : (r.cm / 100).toFixed(1) + " m"}`; });
    const key = `${q.mode}|${ftmOff(sel)}|${sel}|${rs.join()}`;
    if (box.dataset.key === key) return;
    box.dataset.key = key;
    box.innerHTML = `<b>${escHtml(b ? b.label() : hex4(sel))}</b> ${["free", "locked", "mobile"][q.mode] || ""}${q.flags & CAN_FTM ? `, FTM offset ${ftmOff(sel).toFixed(1)} m` : " (doesn't range)"}
      <div class="row"><button data-place="identify">Identify</button><button data-place="free">Free</button><button data-place="mobile">Mobile</button>
      <button data-place="here">Lock here</button><button data-place="gps">Lock at my position</button></div>
      <div class="note">${rs.join(" · ") || "No ranges yet."}</div>`;
  }

  // ---- commands ------------------------------------------------------------------------------------
  // A place, as cm from the origin (p: metres, {x, y}; null: none).
  function setPlace(id, mode, p) {
    net.command(id, CMD_KIND_OP, cmd(OP.SET_PLACE, ["u8", mode], ["u8", p ? HAS_POS | XY : 0],
      ["i32", p ? Math.round(p.x * 100) : 0], ["i32", p ? Math.round(p.y * 100) : 0]));
  }
  function placeXY(id) { const p = pos.get(id); return p ? { x: p.x, y: p.y } : null; }
  function gps() {
    return new Promise((ok, no) => {
      if (!navigator.geolocation) return no(new Error("This browser has no location."));
      navigator.geolocation.getCurrentPosition(p => ok(p.coords), e => no(e), { enableHighAccuracy: true, timeout: 20000 });
    });
  }
  // A location fix: this phone's dot (it only ever stays in this page).
  function onFix(c) {
    me = { lat: c.latitude, lon: c.longitude, acc: c.accuracy };
    if (c.heading !== null && c.heading !== undefined && !isNaN(c.heading) && c.speed > 1 && !compass) heading = c.heading;
  }
  // Following the location while the map is open (and the browser allows it).
  function watch(on) {
    if (!navigator.geolocation) return;
    if (on && watchId === null) watchId = navigator.geolocation.watchPosition(p => { onFix(p.coords); render(); }, () => {}, { enableHighAccuracy: true, maximumAge: 5000 });
    else if (!on && watchId !== null) { navigator.geolocation.clearWatch(watchId); watchId = null; }
  }
  // Which way the phone faces: Chrome on Android gives an absolute (north-referenced) orientation without asking;
  // Safari gives webkitCompassHeading after asking, which needs a tap (asked along with the location).
  let compass = false;
  function onOrient(e) {
    let h = null;
    if (typeof e.webkitCompassHeading === "number") h = e.webkitCompassHeading;
    else if (e.absolute && typeof e.alpha === "number") h = 360 - e.alpha;
    if (h === null) return;
    compass = true;
    heading = (h + ((screen.orientation && screen.orientation.angle) || 0) + 360) % 360;
  }
  function askCompass() {
    const D = window.DeviceOrientationEvent;
    if (D && typeof D.requestPermission === "function") D.requestPermission().then(r => { if (r === "granted") addEventListener("deviceorientation", onOrient); }).catch(() => {});
  }
  // Asked for by a control: the location (which the browser may ask the user about), then following it.
  async function askLocation() {
    askCompass();
    const c = await gps();
    onFix(c);
    watch(el("map-d").open);
    return c;
  }
  async function onSelAction(what) {
    if (sel === null) return;
    const q = places().get(sel) || { mode: PLACE_FREE, flags: 0 }, ll = placeXY(sel);
    if (what === "free") setPlace(sel, PLACE_FREE, ll);
    else if (what === "mobile") setPlace(sel, PLACE_MOBILE, ll);
    else if (what === "here") setPlace(sel, PLACE_LOCKED, ll);
    else if (what === "identify") { const b = buttons.get(sel); if (b) b.send(OP.IDENTIFY, ["u16", 3000]); }
    else if (what === "gps") {
      try {
        const c = await askLocation();
        if (!confirm(`Lock it at your position (to about ${Math.round(c.accuracy)} m)? Stand by it first.`)) return;
        setPlace(sel, PLACE_LOCKED, toXY(c.latitude, c.longitude));
      } catch (e) { alert("No location: " + e.message); }
    }
    void q;
  }
  // The satellite view, around the origin (a wrong origin shows as the nodes on the wrong ground: step it).
  // Turning it on asks for the location too (this phone's dot on the ground); refused, it shows without it.
  function toggleSat() {
    sat = !sat;
    lsSet("mapSat", sat);
    render();
    if (sat && perm !== "granted") askLocation().then(render, () => {});
  }
  // Whether the browser already allows the location, without asking (Permissions API): if so, it's followed while
  // the map is open. Some browsers can't say ("unknown"): then only a control asks.
  function checkPerm() {
    if (!navigator.permissions || !navigator.permissions.query) return;
    navigator.permissions.query({ name: "geolocation" }).then(st => {
      const apply = () => { perm = st.state; watch(perm === "granted" && el("map-d").open); render(); };
      st.onchange = apply;
      apply();
    }).catch(() => {});
  }
  function saveLayout() {
    const pl = places(), ids = nodes(pl).filter(id => (pl.get(id) || {}).mode !== PLACE_LOCKED && pos.has(id));
    if (!ids.length) return;
    if (!confirm(`Save where the map has ${ids.length} unlocked node(s), as where they start next time (they still move to fit)?`)) return;
    for (const id of ids) setPlace(id, (pl.get(id) || {}).mode || PLACE_FREE, placeXY(id));
  }
  function freeAll() {
    const pl = places();
    for (const [id, p] of pl) if (p.mode === PLACE_LOCKED) setPlace(id, PLACE_FREE, placeXY(id));
  }
  function rangeNow() {
    if (net.now() === null) return alert("Not connected to any button.");
    net.command(ALL, CMD_KIND_OP, cmd(OP.RANGE_AT, ["u32", (net.now() + 3000) >>> 0]));
  }

  // ---- pointer: pan, pinch, drag a node ----------------------------------------------------------------
  const ptrs = new Map();
  let drag = null;  // {id, moved} or {pan}
  function local(e) { const r = svg().getBoundingClientRect(); return { x: e.clientX - r.left, y: e.clientY - r.top }; }
  function down(e) {
    const p = local(e);
    ptrs.set(e.pointerId, p);
    svg().setPointerCapture(e.pointerId);
    const g = e.target.closest && e.target.closest(".mnode");
    if (ptrs.size === 1) drag = g ? { id: +g.dataset.id, start: p, moved: false } : { pan: true, start: p, cx: view.cx, cy: view.cy };
    else drag = { pinch: true, d: dist(), scale: view.scale };
  }
  const dist = () => { const [a, b] = [...ptrs.values()]; return Math.hypot(a.x - b.x, a.y - b.y) || 1; };
  function move(e) {
    if (!ptrs.has(e.pointerId) || !drag) return;
    const p = local(e);
    ptrs.set(e.pointerId, p);
    if (drag.pinch && ptrs.size === 2) { view.scale = Math.max(0.05, Math.min(200, drag.scale * dist() / drag.d)); view.fit = false; render(); return; }
    if (Math.hypot(p.x - drag.start.x, p.y - drag.start.y) > 10) drag.moved = true;  // (less: a tap, which wobbles)
    if (!drag.moved) return;
    if (drag.pan) { view.cx = drag.cx - (p.x - drag.start.x) / view.scale; view.cy = drag.cy + (p.y - drag.start.y) / view.scale; view.fit = false; render(); }
    else if (drag.id !== undefined) {
      const q = { x: mx(p.x), y: my(p.y) };
      pos.set(drag.id, q); sol.set(drag.id, { ...q });
      heldAt.set(drag.id, { ...q, until: Infinity });
      view.fit = false; render();
    }
  }
  function up(e) {
    ptrs.delete(e.pointerId);
    const d = drag;
    if (ptrs.size) return;
    drag = null;
    if (!d || d.id === undefined) return;
    if (!d.moved) { sel = sel === d.id ? null : d.id; render(); return; }
    // Dropped: the layout carries on from there (to pop a folded part the right way round). A locked node stays
    // locked, at the new place.
    const h = heldAt.get(d.id);
    if (!h) return;
    if ((places().get(d.id) || {}).mode === PLACE_LOCKED) {
      setPlace(d.id, PLACE_LOCKED, { x: h.x, y: h.y });
      h.until = performance.now() + 10000;
    } else heldAt.delete(d.id);
  }
  function wheel(e) {
    e.preventDefault();
    const p = local(e), x = mx(p.x), y = my(p.y);
    view.scale = Math.max(0.05, Math.min(200, view.scale * (e.deltaY < 0 ? 1.2 : 1 / 1.2)));
    view.cx = x - (p.x - W / 2) / view.scale; view.cy = y + (p.y - H / 2) / view.scale;
    view.fit = false;
    render();
  }

  function init() {
    const s = svg();
    s.addEventListener("pointerdown", down);
    s.addEventListener("pointermove", move);
    s.addEventListener("pointerup", up);
    s.addEventListener("pointercancel", up);
    s.addEventListener("wheel", wheel, { passive: false });
    el("map-sel").addEventListener("click", e => { const b = e.target.closest("button[data-place]"); if (b) onSelAction(b.dataset.place); });
    el("map-sat").addEventListener("click", toggleSat);
    el("map-fit").addEventListener("click", () => { view.fit = true; render(); });
    el("map-rot").addEventListener("click", () => transform((x, y) => { const a = Math.PI / 12; return { x: x * Math.cos(a) - y * Math.sin(a), y: x * Math.sin(a) + y * Math.cos(a) }; }));
    el("map-flip").addEventListener("click", () => transform((x, y) => ({ x: -x, y })));
    el("map-save").addEventListener("click", saveLayout);
    el("map-range").addEventListener("click", rangeNow);
    el("map-free").addEventListener("click", freeAll);
    el("map-cal").addEventListener("click", calibrate);
    el("map-o").addEventListener("click", e => {
      const b = e.target.closest("button[data-o]");
      if (!b) return;
      const o = b.dataset.o;
      if (o === "here") originFromHere();
      else if (o === "field") setOrigin({ ...FIELDS[0], how: FIELDS[0].name });
      else stepOrigin(o === "n" ? 1 : o === "s" ? -1 : 0, o === "e" ? 1 : o === "w" ? -1 : 0);
    });
    el("map-dev").addEventListener("change", render);
    const off = el("map-offset");
    off.value = offsetM;
    off.addEventListener("change", () => { offsetM = +off.value || 0; lsSet("mapOffset", offsetM); render(); });
    el("map-d").addEventListener("toggle", () => { view.fit = true; watch(perm === "granted" && el("map-d").open); render(); });
    addEventListener("deviceorientationabsolute", onOrient);
    checkPerm();
    setInterval(render, 500);
  }
  init();
  return { onRangeItem, onRanges, askRanges, places, render };
})();

// The map (design/map.md): where the nodes are, from their FTM ranges to each other, and roughly where the
// devices they hear are. Everything is worked out here, in metres east and north of the map's origin:
//  - the origin: a point on the earth that only this phone keeps (design/map.md, "Where the map is"); the nodes
//    hold their places as cm from it, so nothing in a button, the timeline or a log says where on earth they are;
//  - places: each node's place event (the latest): free, locked (at a place set from here), or mobile;
//  - ranges: the latest FTM distance each node measured to each other one (live, and asked for on connecting), kept
//    through tries that got no answer (common, even close by) but counting for less with each;
//  - the layout: springs, one per pair, pulled to the measured distance; locked nodes don't move, free ones
//    settle slowly (they're mostly stationary), mobile ones follow quickly. Distances alone can't tell a layout
//    from its mirror image or any turn of it, so it can be flipped and turned by hand, until locked nodes fix it;
//  - each node's own FTM offset (its radio's delays, often tens of metres), in its settings (kept in its NVS), taken
//    off every range it's in; worked out by Calibrate, with the nodes in a pile;
//  - devices: a grid filter each (locate.js, in a worker; design/locating.md), from every node's readings and the
//    misses it reports; drawn as dots or blobs, with the selected one's readings as lines.
// The phone's location: shown (with which way it faces) whenever the browser already allows it, checked without
// asking; asked for only when a control that needs it is used (Satellite with nothing placed yet, Lock at my position).
"use strict";
const map = (() => {
  const PLACE_FREE = 0, PLACE_LOCKED = 1, PLACE_MOBILE = 2, HAS_POS = 1, CAN_FTM = 2;
  const M_PER_DEG = 111320;
  const RANGE_FRESH_MS = 20 * 60e3, MOBILE_FRESH_MS = 60e3;
  // The origin: a game field's point within FIELD_KM of it (the first field without a location), otherwise a point
  // on a ORIGIN_STEP-degree grid (about 220 m) worked out from the phone's location and the nodes' places. Checked again
  // ORIGIN_KEEP_MS on, when connecting to a button: moved only if the phone is far from it and from every node (nearThings).
  const FIELDS = [{ name: "the field", lat: -33.722, lon: 150.894 }];
  const ORIGIN_STEP = 0.002, FIELD_KM = 2, ORIGIN_KEEP_MS = 4 * 3600e3;
  const FAR_KM = 4;  // the phone further than this from the origin and every placed node: the origin is from another place
  const MIN_SCALE = 1e-9;  // pixels per metre: as far out as anyone likes
  // No place further than this from the nearest other thing, node or origin, on a chain back to the origin. A place far
  // from the origin gives away where the origin is on the earth (someone's home, say) to anyone who knows where the node
  // stands; near it, the origin is just a point on the ground here.
  const CHAIN_M = 2000;
  const XY = 4;  // place flags: the position is cm from the origin (PLACE_XY, src/ftm.h)
  const TILE = "https://server.arcgisonline.com/ArcGIS/rest/services/World_Imagery/MapServer/tile/";
  const KIND_COL = ["#999", "#e33", "#fff", "#4af", "#4af", "#4af", "#4af", "#bbb"];
  const ls = (k, d) => { try { const v = localStorage.getItem(k); return v === null ? d : JSON.parse(v); } catch { return d; } };
  const lsSet = (k, v) => { try { localStorage.setItem(k, JSON.stringify(v)); } catch {} };

  const ranges = new Map();  // "a>b" -> {a, b, cm (null: never an answer), spread (m), t (when cm was measured), tried (the last try), fails (tries without an answer since)}
  const FAIL_W = 0.7, MIN_W = 0.05;  // a range's weight in the layout: this much less for each try since that got no answer, down to
  const rangeW = r => Math.max(MIN_W, FAIL_W ** r.fails);
  const tries = new Map();   // "a>b" -> the last TRIES sessions heard live from a to b (true: an answer), for Range success
  const TRIES = 20;
  const pos = new Map();     // node id -> {x, y} (the layout, metres)
  let origin = ls("mapOrigin", null);  // {lat, lon, at (Date.now() it was set), how}
  // scale: pixels per metre. fit: shows every node, until it's first moved or zoomed; from then on only that and Fit change the zoom.
  let view = { cx: 0, cy: 0, scale: 4, fit: true };
  let sat = ls("mapSat", false), offsetM = ls("mapOffset", 0), sel = null;
  let linkMode = ls("mapLink", "plain");  // what the lines between nodes show (map-link)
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
    const near = chain(out);
    for (const [o, p] of out) if (p.pos && !near.has(o)) { p.pos = null; p.flags &= ~HAS_POS; p.far = true; }  // (left from another place: not used)
    return out;
  }
  // The nodes whose places are on a chain from the origin.
  function chain(pl) {
    const got = new Map(), todo = [{ x: 0, y: 0 }];
    while (todo.length) {
      const a = todo.pop();
      for (const [id, p] of pl) if (p.pos && !got.has(id) && Math.hypot(p.pos.x - a.x, p.pos.y - a.y) <= CHAIN_M) { got.set(id, p.pos); todo.push(p.pos); }
    }
    return got;
  }
  const nearEnough = (id, q) => [{ x: 0, y: 0 }, ...[...chain(places())].filter(([o]) => o !== id).map(([, p]) => p)].some(p => Math.hypot(p.x - q.x, p.y - q.y) <= CHAIN_M);
  function putRange(a, b, cm, spread, t) {
    const k = `${a}>${b}`, r = ranges.get(k) || { a, b, cm: null, spread: 0, t, tried: t, fails: 0 };
    ranges.set(k, r);
    if (cm === 0xffff) { r.fails++; if (r.cm === null) r.t = t; }
    else { r.cm = cm; r.spread = spread * 0.05; r.t = t; if (t >= r.tried) r.fails = 0; }
    r.tried = Math.max(r.tried, t);
  }
  // A range item (scan.h, SCAN_KIND_RANGES) in a scan frame: u16 node, u16 cm, u8 spread (5 cm), from the origin.
  function onRangeItem(origin, dv, o, end, age) {
    const t = performance.now() - age;
    for (let p = o; p + 5 <= end; p += 5) {
      const b = dv.getUint16(p, true), cm = dv.getUint16(p + 2, true), k = `${origin}>${b}`;
      putRange(origin, b, cm, dv.getUint8(p + 4), t);
      if (!tries.has(k)) tries.set(k, []);
      const l = tries.get(k);
      l.push(cm !== 0xffff);
      if (l.length > TRIES) l.shift();
    }
  }
  // The ranges a button has kept (asked for on connecting): u16 from, u16 to, u16 cm, u8 spread, u16 age s.
  function onRanges(dv) {
    const now = performance.now();
    for (let p = 6; p + 9 <= dv.byteLength; p += 9) {
      const a = dv.getUint16(p, true), b = dv.getUint16(p + 2, true), t = now - dv.getUint16(p + 7, true) * 1000;
      const had = ranges.get(`${a}>${b}`), cm = dv.getUint16(p + 4, true);
      // (The age is in whole seconds: one within 1.5 s of a try already here is that try.)
      if (!had || had.tried + 1500 < t || (had.cm === null && cm !== 0xffff)) putRange(a, b, cm, dv.getUint8(p + 6), t);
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
  // The places of the nodes that are here now (none of those placed: of any), and their middle.
  function placed(pl) {
    const all = [...pl].filter(([, p]) => p.pos), here = all.filter(([id]) => { const b = buttons.get(id); return b && b.live(); });
    return (here.length ? here : all).map(([, p]) => p.pos);
  }
  const middle = ps => ps.length ? { x: ps.reduce((a, p) => a + p.x, 0) / ps.length, y: ps.reduce((a, p) => a + p.y, 0) / ps.length } : { x: 0, y: 0 };
  // This phone is within FAR_KM of the origin or of any placed node: the origin fits here, and moving it would put every
  // node placed from then on wrong to the ones placed before (a network can be kilometres across).
  const nearThings = (phone, pl) => { const p = toXY(phone.lat, phone.lon); return [{ x: 0, y: 0 }, ...chain(pl).values()].some(q => Math.hypot(p.x - q.x, p.y - q.y) < FAR_KM * 1000); };
  // It isn't: the origin is one from another place.
  function originFar(pl) {
    if (!me || !origin || drag || nearThings(me, pl)) return false;
    const o = originFor(me, pl);
    return Math.abs(o.lat - origin.lat) > 1e-6 || Math.abs(o.lon - origin.lon) > 1e-6;
  }
  function originFor(phone, pl) {
    if (!phone) return { ...FIELDS[0], how: "field (no location)" };
    const f = FIELDS.find(x => kmBetween(phone, x) < FIELD_KM);
    if (f) return { lat: f.lat, lon: f.lon, how: f.name };
    const ps = placed(pl), c = middle(ps);
    const lat = phone.lat - c.y / M_PER_DEG, lon = phone.lon - c.x / (M_PER_DEG * Math.cos(phone.lat * Math.PI / 180));
    return { lat: +snap(lat).toFixed(3), lon: +snap(lon).toFixed(3), how: ps.length ? "from your location and the nodes" : "from your location" };
  }
  function setOrigin(o) {
    origin = { lat: o.lat, lon: o.lon, how: o.how, at: Date.now() };
    lsSet("mapOrigin", origin);
    render();
  }
  // Due (none yet, or older than ORIGIN_KEEP_MS): worked out again once connected to a button and its places are in
  // (or 10 s on), with the location only if the browser already allows it (never asking).
  let originBusy = false, connectedAt = 0;
  function checkOrigin(pl) {
    const up = typeof net !== "undefined" && net.up().length > 0;
    if (!up) { connectedAt = 0; return; }
    if (!connectedAt) connectedAt = performance.now();
    if (originBusy) return;
    if (originFar(pl)) return setOrigin(originFor(me, pl));
    if (origin && Date.now() - origin.at < ORIGIN_KEEP_MS) return;
    if (![...pl.values()].some(p => p.pos) && performance.now() - connectedAt < 10000) return;
    originBusy = true;
    const done = phone => {
      originBusy = false;
      if (origin && (!phone || nearThings(phone, places()))) { origin.at = Date.now(); lsSet("mapOrigin", origin); return; }  // (still the right one, as far as anyone can tell)
      setOrigin(originFor(phone, places()));
    };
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
  // Pairs with a measured distance (both ways averaged, by weight), metres; w: the weight of the better way.
  function edges(ids, pl) {
    const now = performance.now(), have = new Set(ids), by = new Map();
    for (const r of ranges.values()) {
      if (r.cm === null || !have.has(r.a) || !have.has(r.b)) continue;
      const mobile = [r.a, r.b].some(id => (pl.get(id) || {}).mode === PLACE_MOBILE);
      if (now - r.t > (mobile ? MOBILE_FRESH_MS : RANGE_FRESH_MS)) continue;
      const k = r.a < r.b ? `${r.a}-${r.b}` : `${r.b}-${r.a}`;
      const e = by.get(k) || { i: Math.min(r.a, r.b), j: Math.max(r.a, r.b), sum: 0, n: 0, spread: 0, w: 0, fails: Infinity };
      const w = rangeW(r);
      e.sum += w * r.cm / 100; e.n += w; e.w = Math.max(e.w, w); e.fails = Math.min(e.fails, r.fails); e.spread = Math.max(e.spread, r.spread);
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
    let e = 0, n = 0;
    for (const r of es) { const a = sol.get(r.i), b = sol.get(r.j); e += r.w * Math.abs(Math.hypot(a.x - b.x, a.y - b.y) - r.d); n += r.w; }
    return n ? e / n : 0;
  }
  function solve(ids, pl, es) {
    const lockAt = new Map();
    for (const id of ids) {
      const p = pl.get(id), hint = p && p.pos ? { ...p.pos } : null;
      if (hint) {
        if (p.mode === PLACE_LOCKED) lockAt.set(id, hint);
        else if (!sol.has(id)) sol.set(id, { ...hint });
      } else if (p && p.mode === PLACE_LOCKED && pos.has(id)) {
        // Locked, but with no place this page can use (an older button keeps a latitude and longitude, and drops
        // the x/y it's sent): it stays where it is rather than moving with the layout.
        lockAt.set(id, { ...pos.get(id) });
      }
    }
    for (const id of [...sol.keys()]) if (!ids.includes(id)) sol.delete(id);
    // A locked node being dragged (or just dropped, until its new place comes back as an event) is held where the
    // finger has it, and everything else fits round it.
    for (const [id, q] of heldAt) {
      // Dropped: held until its new place comes back as an event (or a minute: it didn't), so it doesn't jump back
      // to the old one meanwhile.
      const p = pl.get(id), back = q.until !== Infinity && p && p.pos && Math.hypot(p.pos.x - q.x, p.pos.y - q.y) < 0.05;
      if (performance.now() > q.until || back) heldAt.delete(id);
      else if (lockAt.has(id)) lockAt.set(id, { x: q.x, y: q.y });
    }
    for (const [id, q] of lockAt) sol.set(id, { ...q });
    // A node being dragged now (free or mobile too) stays under the finger, and the rest fit round it.
    const fixed = new Map(lockAt);
    for (const [id, q] of heldAt) if (q.until === Infinity) fixed.set(id, { x: q.x, y: q.y });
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
    for (const [id, q] of fixed) sol.set(id, { ...q });
    const nb = new Map(ids.map(id => [id, []]));
    for (const e of es) {
      if (mob(e.i) || !mob(e.j)) nb.get(e.i).push([e.j, e]);
      if (mob(e.j) || !mob(e.i)) nb.get(e.j).push([e.i, e]);
    }
    for (let it = 0; it < 30; it++) {
      for (const id of ids) {
        if (fixed.has(id) || !nb.get(id).length) continue;
        const p = sol.get(id);
        let x = 0, y = 0, ws = 0;
        for (const [o, e] of nb.get(id)) {
          const q = sol.get(o), dx = p.x - q.x, dy = p.y - q.y, len = Math.hypot(dx, dy) || 0.01, w = e.w / (1 + e.spread * e.spread);
          x += w * (q.x + e.d * dx / len); y += w * (q.y + e.d * dy / len); ws += w;
        }
        sol.set(id, { x: x / ws, y: y / ws });
      }
    }
    for (const id of ids) {
      const t = sol.get(id), m = (pl.get(id) || {}).mode, k = m === PLACE_LOCKED || fixed.has(id) || !pos.has(id) ? 1 : m === PLACE_MOBILE ? 0.8 : 0.25;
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

  // ---- devices (design/locating.md) --------------------------------------------------------------
  // Each second, the reports that came in (devices.takeObs) go to the locating engine (locate.js) in a worker, with
  // the nodes' places, and its answer is what's drawn. The model's settings and each tracker's own level (from the
  // sack calibration) are kept in this browser.
  const LOC_SET = "locateSet", LEVELS = "trackerLevels";
  const loc = { w: null, e: null, busy: false, pend: [], res: new Map(), grid: null, selP: null, heat: null, at: 0, id: 0 };
  let selDev = null, look = ls("mapLook", "dots");
  // Shown places ease towards the engine's, so a device moves from one place to the next rather than jumping: in
  // about a second when it's well placed, a few when it isn't.
  const shown = new Map();  // key -> {x, y, t}
  function eased(d) {
    const now = performance.now(), had = shown.get(d.key);
    let q;
    if (!had) q = { x: d.x, y: d.y };
    else {
      const tau = Math.min(4, 0.8 + d.sd / 10), k = 1 - Math.exp(-Math.min(1000, now - had.t) / 1000 / tau);
      q = { x: had.x + (d.x - had.x) * k, y: had.y + (d.y - had.y) * k };
    }
    shown.set(d.key, { ...q, t: now });
    return q;
  }
  const locSet = () => ls(LOC_SET, {});
  const levels = () => ls(LEVELS, {});
  function locStart() {
    try { loc.w = new Worker("locate.js"); loc.w.onmessage = e => { if (e.data.op === "step") locDone(e.data); else if (loc.onReplay) loc.onReplay(e.data); }; }
    catch { loc.w = null; loc.e = Locate.create(); }
  }
  function locTick() {
    const obs = devices.takeObs();
    if (sack) sackTake(obs);
    if (el("map-dev").value === "none") { loc.res.clear(); loc.pend = []; return; }
    loc.pend.push(...obs);
    if (loc.busy) return;
    const pl = places(), now = performance.now();
    const nodes = nodesOf(pl).filter(id => pos.has(id)).map(id => ({ id, ...pos.get(id), mobile: (pl.get(id) || {}).mode === PLACE_MOBILE }));
    const m = { op: "step", id: ++loc.id, t: now, dt: loc.at ? (now - loc.at) / 1000 : 1, nodes, obs: loc.pend, sel: selDev,
      track: Object.entries(levels()).map(([key, level]) => ({ key, level })), set: locSet() };
    loc.pend = []; loc.at = now;
    if (loc.w) { loc.busy = true; loc.w.postMessage(m); }
    else locDone(loc.e.step(m));
  }
  const nodesOf = pl => nodes(pl);
  function locDone(r) {
    loc.busy = false;
    loc.res = new Map((r.devs || []).map(d => [d.key, d]));
    loc.grid = r.grid; loc.selP = r.selP || null; loc.heat = null;
    render();
  }
  // The selected device's grid as a picture (brighter where it's more likely), placed over the cells.
  function heat() {
    if (loc.heat || !loc.selP || !loc.grid) return loc.heat;
    const g = loc.grid, c = document.createElement("canvas");
    c.width = g.nx; c.height = g.ny;
    const x = c.getContext("2d"), im = x.createImageData(g.nx, g.ny);
    let top = 0;
    for (const v of loc.selP) top = Math.max(top, v);
    // Against an even spread (every cell alike: nothing known), on a log scale: so a device that could be anywhere
    // shows nothing, rather than the whole grid at full strength.
    const N = loc.selP.length, span = Math.log(Math.max(3, top * N));
    for (let j = 0; j < g.ny; j++) for (let i = 0; i < g.nx; i++) {
      const a = Math.max(0, Math.min(1, Math.log(Math.max(1e-12, loc.selP[j * g.nx + i] * N)) / span)), o = ((g.ny - 1 - j) * g.nx + i) * 4;
      im.data[o] = 255; im.data[o + 1] = 200; im.data[o + 2] = 0; im.data[o + 3] = Math.round(a * 200);
    }
    x.putImageData(im, 0, 0);
    return loc.heat = c.toDataURL();
  }
  // An ellipse holding about the share k gives (1.18: 50 %, 2.15: 90 %) of a device, from its spread.
  function ell(d, k, cls, col) {
    const a = d.xx, b = d.xy, c = d.yy, m = (a + c) / 2, q = Math.sqrt(((a - c) / 2) ** 2 + b * b);
    const l1 = Math.max(0.25, m + q), l2 = Math.max(0.25, m - q), th = 0.5 * Math.atan2(2 * b, a - c) * 180 / Math.PI;
    const cx = sx(d.mx), cy = sy(d.my);
    return `<ellipse class="${cls}" cx="${cx}" cy="${cy}" rx="${k * Math.sqrt(l1) * view.scale}" ry="${k * Math.sqrt(l2) * view.scale}" transform="rotate(${-th} ${cx} ${cy})" style="fill:${col}"/>`;
  }
  // A dot-sized symbol shaped like the device's uncertainty (locate.js, comps): two circles when it could be in either
  // of two places (the larger, filled, is the likelier, here; the other points the way to the second place); a ring
  // when it's somewhere round one node; otherwise an ellipse along its spread (up to 4:1), the size of a dot.
  function symbol(d, a, col, big) {
    const r0 = big ? 5 : 3.5, X = sx(a.x), Y = sy(a.y), c = d.comps && d.comps[0];
    if (c && d.comps.length > 1 && d.comps[1].m >= 0.3 * c.m) {
      const o = d.comps[1], dx = sx(o.x) - sx(c.x), dy = sy(o.y) - sy(c.y), L = Math.hypot(dx, dy) || 1, share = c.m / (c.m + o.m);
      const r1 = r0 * (0.7 + 0.6 * share), r2 = r0 * (0.7 + 0.6 * (1 - share)), k = (r1 + r2 + 1) / L;
      return `<circle class="mdev" cx="${X}" cy="${Y}" r="${r1.toFixed(1)}" fill="${col}"/><circle class="mdev mring2" cx="${X + dx * k}" cy="${Y + dy * k}" r="${r2.toFixed(1)}" style="stroke:${col}"/>`;
    }
    if (c && c.ring) return `<circle class="mdev mring2" cx="${X}" cy="${Y}" r="${r0 + 0.5}" style="stroke:${col}"/>`;
    if (!c) return `<circle class="mdev" cx="${X}" cy="${Y}" r="${r0}" fill="${col}"/>`;
    const m = (c.xx + c.yy) / 2, q = Math.sqrt(((c.xx - c.yy) / 2) ** 2 + c.xy * c.xy), l1 = m + q, l2 = Math.max(1e-6, m - q);
    const asp = Math.min(4, Math.sqrt(Math.max(1, l1 / l2))), th = 0.5 * Math.atan2(2 * c.xy, c.xx - c.yy) * 180 / Math.PI;
    return `<ellipse class="mdev" cx="${X}" cy="${Y}" rx="${(r0 * Math.sqrt(asp)).toFixed(1)}" ry="${(r0 / Math.sqrt(asp)).toFixed(1)}" transform="rotate(${(-th).toFixed(0)} ${X} ${Y})" fill="${col}"/>`;
  }
  function drawDevices(name) {
    const kinds = el("map-dev").value;
    if (kinds === "none") return "";
    let out = "", defs = "", gid = 0;
    const sd = selDev && loc.res.get(selDev), locators = look === "locators";
    if (locators && sd && heat()) {
      const g = loc.grid;
      out += `<image href="${loc.heat}" x="${sx(g.x0)}" y="${sy(g.y0 + g.ny * g.cell)}" width="${g.nx * g.cell * view.scale}" height="${g.ny * g.cell * view.scale}" preserveAspectRatio="none" opacity="0.7"/>`;
    }
    const at = new Map();
    for (const d of loc.res.values()) {
      if (d.heardAgo > 60000 || (kinds === "itag" && d.kind !== 1)) continue;
      at.set(d.key, eased(d));
      if (look === "blobs") out += (d.key === selDev ? ell(d, 2.15, "mblob90", KIND_COL[d.kind] || "#999") : "") + ell(d, 1.18, "mblob", KIND_COL[d.kind] || "#999");
    }
    for (const k of [...shown.keys()]) if (!at.has(k)) shown.delete(k);
    // A line from (x, y) towards the node at p: opacity o at the device, falling to a tenth of it by fade px, and a
    // tenth from there to the node.
    const line = (x, y, p, o, fade, cls, w) => {
      const X = sx(x), Y = sy(y), NX = sx(p.x), NY = sy(p.y), L = Math.hypot(NX - X, NY - Y) || 1, f = Math.min(1, fade / L), id = `mg${gid++}`;
      defs += `<linearGradient id="${id}" gradientUnits="userSpaceOnUse" x1="${X}" y1="${Y}" x2="${NX}" y2="${NY}"><stop offset="0" stop-color="#fd4" stop-opacity="${o.toFixed(2)}"/><stop offset="${f.toFixed(3)}" stop-color="#fd4" stop-opacity="${(o / 10).toFixed(3)}"/><stop offset="1" stop-color="#fd4" stop-opacity="${(o / 10).toFixed(3)}"/></linearGradient>`;
      return `<line class="${cls}" x1="${X}" y1="${Y}" x2="${NX}" y2="${NY}" stroke="url(#${id})"${w ? ` stroke-width="${w}"` : ""}/>`;
    };
    // Each reading counts for less as it ages (the device may have moved since), so its line fades: by about a
    // third every 6 s. Louder readings are more opaque.
    const strength = (dbm, age) => Math.max(0.2, Math.min(1, (dbm + 100) / 45)) * Math.exp(-age / 6000);
    if (look === "hairy") {
      for (const d of loc.res.values()) {
        const a = at.get(d.key);
        if (!a) continue;
        for (const [node, dbm, age] of d.seen) {
          const p = pos.get(node), o = strength(dbm, age);
          if (p && o >= 0.04) out += line(a.x, a.y, p, o, 50, "mhair");
        }
        // A node that reports it missed it: a short broken piece of line towards it, 20 to 30 px out.
        for (const node of d.missed) {
          const p = pos.get(node);
          if (!p) continue;
          const X = sx(a.x), Y = sy(a.y), dx = sx(p.x) - X, dy = sy(p.y) - Y, L = Math.hypot(dx, dy) || 1;
          if (L > 32) out += `<line class="mstub" x1="${X + dx / L * 20}" y1="${Y + dy / L * 20}" x2="${X + dx / L * 30}" y2="${Y + dy / L * 30}"/>`;
        }
      }
    }
    // Locators: the selected device's readings as lines all the way to the nodes, thicker for louder; a hollow ring
    // on each node that reports it missed it.
    if (locators && sd && at.has(sd.key)) {
      const a = at.get(sd.key);
      for (const [node, dbm, age] of sd.seen) {
        const p = pos.get(node), o = strength(dbm, age);
        if (p && o >= 0.04) out += line(a.x, a.y, p, Math.min(1, o * 1.2), 100000, "mline", (1 + 4 * Math.max(0, Math.min(1, (dbm + 100) / 50))).toFixed(1));
      }
      for (const node of sd.missed) { const p = pos.get(node); if (p) out += `<circle class="mmiss" cx="${sx(p.x)}" cy="${sy(p.y)}" r="13"><title>${escHtml(name(node))} missed it</title></circle>`; }
    }
    // Every device as a solid, dot-sized symbol (so they can be counted), under the nodes (so a tap near a node is the node's).
    for (const d of loc.res.values()) {
      const a = at.get(d.key);
      if (!a) continue;
      const col = KIND_COL[d.kind] || "#999", big = d.kind === 1;
      out += `<g class="mdevg${d.key === selDev ? " sel" : ""}" data-key="${d.key}"><circle class="mhit" cx="${sx(a.x)}" cy="${sy(a.y)}" r="9"/>${symbol(d, a, col, big)}<title>${DEV_KIND[d.kind] || "?"} ${d.key}: give or take ${d.sd.toFixed(0)} m</title></g>`;
      if (big) out += `<text class="mdevl" x="${sx(a.x) + 7}" y="${sy(a.y) + 4}">${d.key.slice(-5)}</text>`;
    }
    return { under: `<defs>${defs}</defs>` + out, over: "" };
  }

  // ---- calibrating trackers: all of them in a sack, shaken about beside a node (or among a few) ----------------
  // Each tag's level: its mean reading less the mean over all of them, at each node that hears most of them,
  // averaged over those nodes. Kept in this browser, by address.
  const SACK_MS = 120000;
  let sack = null;  // {until, by: Map(key -> Map(node -> [sum, n]))}
  function sackStart() {
    if (net.now() === null) return alert("Not connected to any button.");
    if (!confirm("Calibrate the trackers: put them all in a sack beside a node (or among a few), then shake it about for 2 minutes, " +
      "so the ways they face average out. Phones and buttons are left out. Start?")) return;
    sack = { until: performance.now() + SACK_MS, by: new Map() };
  }
  function sackTake(obs) {
    for (const o of obs) for (const [key, dbm, , , kind] of o.heard) {
      if (kind >= 2 && kind <= 6) continue;
      const m = sack.by.get(key) || new Map(), a = m.get(o.node) || [0, 0];
      a[0] += dbm; a[1]++; m.set(o.node, a); sack.by.set(key, m);
    }
    if (performance.now() > sack.until) sackFinish();
  }
  function sackFinish() {
    const by = sack.by;
    sack = null;
    const tags = [...by.keys()], nodeIds = new Set();
    for (const m of by.values()) for (const [n, a] of m) if (a[1] >= 3) nodeIds.add(n);
    const use = [...nodeIds].filter(n => tags.filter(t => (by.get(t).get(n) || [0, 0])[1] >= 3).length >= Math.max(2, tags.length / 2));
    if (tags.length < 2 || !use.length) return alert("Not enough heard to compare (at least two trackers, at a node that hears most of them).");
    const mean = (t, n) => { const a = by.get(t).get(n); return a && a[1] >= 3 ? a[0] / a[1] : null; };
    const off = new Map();
    for (const n of use) {
      const vals = tags.map(t => mean(t, n)).filter(v => v !== null), avg = vals.reduce((a, b) => a + b, 0) / vals.length;
      for (const t of tags) { const v = mean(t, n); if (v === null) continue; const q = off.get(t) || [0, 0]; q[0] += v - avg; q[1]++; off.set(t, q); }
    }
    const list = [...off].map(([t, q]) => [t, q[0] / q[1]]).sort((a, b) => b[1] - a[1]);
    if (!confirm(`${list.length} trackers, from ${use.length} node(s):\n` + list.map(([t, v]) => `${t}  ${v >= 0 ? "+" : ""}${v.toFixed(1)} dB`).join("\n") + "\nKeep these?")) return;
    const lv = levels();
    for (const [t, v] of list) lv[t] = +v.toFixed(1);
    lsSet(LEVELS, lv);
  }

  // ---- placing: the model's settings, replaying logs, fitting the field --------------------------------------
  const SET_FIELDS = [
    ["level", "1 m level", "dBm"], ["btnLevel", "Buttons' 1 m level", "dBm (blank: as above)"], ["exp", "Exponent", ""],
    ["sigma", "Scatter", "dB"], ["tail", "Weak side's weight", ""], ["tailDb", "Weak side down to", "dB"],
    ["sens", "Heard half the time at", "dBm"], ["p0", "Heard close by", "of adverts"], ["speed", "Spread", "m/s"],
    ["missN", "Misses push from", "in a row"], ["missS", "and", "s unheard"],
  ];
  function setUi() {
    const box = el("loc-set"), cur = { ...Locate.DEF, ...locSet() };
    box.innerHTML = SET_FIELDS.map(([k, label, unit]) => `<label>${label} <input data-k="${k}" type="number" class="num" step="any" style="width:4.5em" value="${cur[k] ?? ""}"> ${unit}</label>`).join("") +
      (Object.keys(cur.nodeG || {}).length ? ` <span class="note">Node offsets: ${Object.entries(cur.nodeG).map(([n, g]) => `${escHtml(nameOf(+n))} ${g > 0 ? "+" : ""}${g.toFixed(1)}`).join(", ")} dB</span>` : "");
  }
  const nameOf = id => { const b = buttons.get(id); return b ? b.label() : hex4(id); };
  function setChanged(e) {
    const i = e.target.closest("input[data-k]");
    if (!i) return;
    const st = locSet();
    if (i.value === "" || isNaN(+i.value)) delete st[i.dataset.k]; else st[i.dataset.k] = +i.value;
    lsSet(LOC_SET, st);
  }
  let logs = null;  // the loaded logs' reports, oldest first (locate.js's obs)
  async function loadLogs(files) {
    const all = [];
    let kinds = new Set();
    for (const f of files) {
      let b = await f.arrayBuffer();
      const z = new Uint8Array(b, 0, Math.min(2, b.byteLength));
      if (z[0] === 0x1f && z[1] === 0x8b) b = await new Response(new Blob([b]).stream().pipeThrough(new DecompressionStream("gzip"))).arrayBuffer();  // (a page recording is saved compressed)
      const head = String.fromCharCode(...new Uint8Array(b, 0, Math.min(8, b.byteLength)));
      if (head === "SLOGFILE") { all.push(...slog.readLog(b)); kinds.add("log"); }
      else if (head === "PAGEREC1") { all.push(...slog.readRec(b)); kinds.add("rec"); }
      else alert(`${f.name}: not a scan log or a page recording`);
    }
    if (kinds.size > 1) { logs = null; el("loc-span").textContent = ""; return alert("Replay scan logs or page recordings, not both at once (their clocks differ)."); }
    all.sort((a, b) => a.t - b.t);
    logs = all.length ? all : null;
    const ns = new Set(all.map(o => o.node));
    el("loc-span").textContent = logs ? `${((all[all.length - 1].t - all[0].t) / 60000).toFixed(1)} min from ${ns.size} node(s): ${[...ns].map(nameOf).join(", ")}` : "nothing in them";
  }
  const nodeOfKey = k => parseInt(k.slice(12, 14) + k.slice(15), 16);  // a button's advert: its node id is the address's last two bytes
  function replayInput() {
    const from = +el("loc-from").value || 0, len = +el("loc-len").value || 10, t0 = logs[0].t + from * 60000, t1 = t0 + len * 60000;
    const steps = [];
    let cur = null, prev = null;
    for (const o of logs) {
      if (o.t < t0 || o.t >= t1) continue;
      const k = Math.floor((o.t - logs[0].t) / 1000);
      if (!cur || cur.k !== k) { steps.push(cur = { k, t: o.t, dt: prev === null ? 1 : Math.min(10, k - prev), obs: [] }); prev = k; }
      cur.obs.push(o);
    }
    const pl = places(), nodes = nodesOf(pl).filter(id => pos.has(id)).map(id => ({ id, ...pos.get(id), mobile: (pl.get(id) || {}).mode === PLACE_MOBILE }));
    const truth = {};
    for (const s of steps) for (const o of s.obs) for (const e of o.heard) {
      if (e[4] !== 2 || truth[e[0]]) continue;
      const p = pos.get(nodeOfKey(e[0]));
      if (p) truth[e[0]] = { x: p.x, y: p.y };
    }
    return { steps, nodes, truth, track: Object.keys(truth).map(key => ({ key, level: 0 })) };
  }
  // Runs a replay in a worker of its own (the live one carries on): resolves with locate.js's replay result.
  function replay(inp, set) {
    return new Promise(ok => {
      let w;
      try { w = new Worker("locate.js"); } catch { ok(Locate.replay({ ...inp, set })); return; }
      w.onmessage = e => {
        if (e.data.op === "progress") el("loc-out").textContent = `replaying… ${Math.round(e.data.f * 100)} %`;
        else if (e.data.op === "replay") { w.terminate(); ok(e.data.r); }
      };
      w.postMessage({ op: "replay", ...inp, set });
    });
  }
  const resultText = r => !r.n ? "nothing to measure: no button's adverts heard by nodes on the map" :
    `buttons placed: half within ${r.median.toFixed(1)} m, 9 in 10 within ${r.p90.toFixed(1)} m; where they really are was inside the ` +
    `50 % area ${Math.round(r.in50 * 100)} % of the time and the 90 % area ${Math.round(r.in90 * 100)} % (about 50 and 90 if the spreads are right)`;
  async function runReplay() {
    if (!logs) return alert("Load scan logs (from each button's Advanced section) or a page recording first.");
    const inp = replayInput();
    if (!inp.steps.length) return alert("Nothing in that stretch.");
    if (!Object.keys(inp.truth).length) return alert("No button's adverts are in these logs from nodes on the map: nothing to measure against.");
    const r = await replay(inp, locSet());
    el("loc-out").innerHTML = `With these settings, ${resultText(r)}.<br>` + r.per.map(([k, e]) => `${escHtml(nameOf(nodeOfKey(k)))} ${e.toFixed(1)} m`).join(" · ");
  }
  // The field from the buttons' adverts to each other (at the distances the map has between them): the 1 m level
  // and exponent by least squares, then each receiving node's own offset (its mean misfit, shrunk towards 0 where
  // it has few readings). Replayed with and without, to see whether it helps.
  let fitted = null;
  async function fitField() {
    if (!logs) return alert("Load scan logs or a page recording first.");
    const rows = [];
    for (const o of logs) {
      const pr = pos.get(o.node);
      if (!pr) continue;
      for (const e of o.heard) {
        if (e[4] !== 2) continue;
        const pt = pos.get(nodeOfKey(e[0]));
        if (!pt) continue;
        const d = Math.hypot(pr.x - pt.x, pr.y - pt.y);
        if (d >= 1) rows.push({ rx: o.node, x: -10 * Math.log10(Math.hypot(d, 1)), r: e[1] });
      }
    }
    if (rows.length < 30) return alert("Too few readings between buttons on the map to fit.");
    const n = rows.length, mx = rows.reduce((a, q) => a + q.x, 0) / n, my = rows.reduce((a, q) => a + q.r, 0) / n;
    const sxy = rows.reduce((a, q) => a + (q.x - mx) * (q.r - my), 0), sxx = rows.reduce((a, q) => a + (q.x - mx) ** 2, 0);
    const exp = sxx > 0 ? sxy / sxx : 2.5, L = my - exp * mx;
    const g = new Map();
    for (const q of rows) { const a = g.get(q.rx) || [0, 0]; a[0] += q.r - (L + exp * q.x); a[1]++; g.set(q.rx, a); }
    const nodeG = {};
    for (const [id, [sum, c]] of g) nodeG[id] = +(sum / (c + 20)).toFixed(1);
    const base = locSet();
    fitted = { ...base, exp: +exp.toFixed(2), btnLevel: +L.toFixed(1), nodeG };
    const inp = replayInput();
    const before = await replay(inp, base), after = await replay(inp, fitted), afterNoG = await replay(inp, { ...fitted, nodeG: {} });
    el("loc-out").innerHTML = `From ${rows.length} readings between buttons: ${L.toFixed(1)} dBm at 1 m, exponent ${exp.toFixed(2)}; node offsets ` +
      Object.entries(nodeG).map(([id, v]) => `${escHtml(nameOf(+id))} ${v > 0 ? "+" : ""}${v}`).join(", ") + " dB.<br>" +
      `Now: ${resultText(before)}.<br>With the fit: ${resultText(after)}.<br>With the fit but no node offsets: ${resultText(afterNoG)}.<br>` +
      `<button id="loc-use">Use the fit</button> <button id="loc-use-nog">Use it without node offsets</button>`;
  }
  function useFit(withG) {
    if (!fitted) return;
    lsSet(LOC_SET, withG ? fitted : { ...fitted, nodeG: {} });
    setUi();
    el("loc-out").textContent = "In use (exponent and the buttons' level; the trackers' 1 m level stays as it was).";
  }

  // ---- calibrating: all the nodes in a pile --------------------------------------------------------
  // Every node's radio adds its own delay to every range it's in, so a pair reads about (true distance + its offset
  // + the other's). With every node in a pile, the true distances are all about the same (PILE_M), and each pair
  // gives a sum of two offsets: least squares over all the pairs gives each node's (3 or more nodes; two just
  // split it evenly). Ranges are raw from the nodes; each offset is kept in that node's settings (NVS), so every
  // page uses them.
  const PILE_M = 0.5;
  // Long enough for every node to have been the responder once (src/ftm.c: slots of 8 s plus a window of 700 ms +
  // 100 ms per initiator in whole seconds; fixed and mobile responders in turn, so up to twice the nodes' slots),
  // and one more slot.
  let cal = null;  // {since, until}
  function calibrate() {
    if (net.now() === null) return alert("Not connected to any button.");
    const pl = places(), n = nodes(pl).filter(id => (pl.get(id) || {}).flags & CAN_FTM).length;
    if (n < 2) return alert("Calibrating needs at least two nodes that range (three or more to tell their offsets apart).");
    if (!confirm(`Calibrate the ${n} nodes: are they all in a pile, within about a metre of each other? ` +
      `They'll range each other (about ${Math.round(calMs(n) / 1000)} s), and then each one's offset is set.`)) return;
    cal = { since: performance.now(), until: performance.now() + calMs(n) };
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
  // The nodes that are here now (none: all there are), and this phone if it's near them.
  function fit(ids) {
    const live = ids.filter(id => { const b = buttons.get(id); return b && b.live() && pos.has(id); });
    const ps = (live.length ? live : ids).map(id => pos.get(id)).filter(Boolean);
    if (me) {
      const m = toXY(me.lat, me.lon), c = middle(ps);
      if (!ps.length || Math.hypot(m.x - c.x, m.y - c.y) < 500) ps.push(m);
    }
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
  // The lines between nodes, as linkMode has them: each {i, j, cls or col, label, title}.
  const GOOD = "#5d5", FAIR = "#fd4", POOR = "#f55";
  function links(ids, es, name) {
    const far = (i, j) => { const a = pos.get(i), b = pos.get(j); return Math.hypot(a.x - b.x, a.y - b.y); };
    const pair = (i, j) => `${name(i)}–${name(j)}`;
    if (linkMode === "none") return [];
    if (linkMode === "ok") {
      const by = new Map();
      for (const [k, l] of tries) {
        const [a, b] = k.split(">").map(Number), i = Math.min(a, b), j = Math.max(a, b);
        if (!pos.has(i) || !pos.has(j) || !ids.includes(i) || !ids.includes(j)) continue;
        const e = by.get(`${i}-${j}`) || { i, j, ok: 0, n: 0, ways: [] }, ok = l.filter(Boolean).length;
        e.ok += ok; e.n += l.length; e.ways.push(`${name(a)} to ${name(b)}: ${ok} of ${l.length}`);
        by.set(`${i}-${j}`, e);
      }
      return [...by.values()].map(e => {
        const f = e.ok / e.n;
        return { ...e, col: f >= 0.75 ? GOOD : f >= 0.4 ? FAIR : POOR, label: `${Math.round(100 * f)}%`, title: `Ranging tries answered. ${e.ways.join(", ")}` };
      });
    }
    if (linkMode === "ble") {
      // From each node's latest status (logged when its links change, or every half hour), so the signal can be old.
      const by = new Map();
      for (const a of ids) {
        const b = buttons.get(a);
        if (!b || !b.live() || !b.state) continue;
        for (const x of b.state.neighbours) {
          if (!ids.includes(x.id) || !pos.has(x.id) || !pos.has(a)) continue;
          const i = Math.min(a, x.id), j = Math.max(a, x.id), e = by.get(`${i}-${j}`) || { i, j, rssi: [], phy: 0, ways: [] };
          if (x.rssi !== 127) { e.rssi.push(x.rssi); e.ways.push(`${name(a)} hears ${name(x.id)} at ${x.rssi} dBm`); }
          e.phy = e.phy || x.phy;
          by.set(`${i}-${j}`, e);
        }
      }
      return [...by.values()].map(e => {
        const w = e.rssi.length ? Math.min(...e.rssi) : null, phy = PHY[e.phy] || "?";
        return { ...e, col: w === null ? "#aaa" : w >= -75 ? GOOD : w >= -88 ? FAIR : POOR, label: `${e.rssi.join("/") || "?"} ${phy}`,
          title: `BLE link, ${phy}. ${e.ways.join(", ") || "No signal reading"} (as of their latest status)` };
      });
    }
    return es.map(e => {
      const m = far(e.i, e.j), a = Math.abs(e.d - m);
      const l = { i: e.i, j: e.j, title: `${pair(e.i, e.j)}: ${e.d.toFixed(1)} m measured, ${m.toFixed(1)} m is what fits${e.fails ? ` (no answer to the last ${e.fails > 1 ? `${e.fails} tries` : "try"} since, so it counts for less)` : ""}` };
      if (linkMode === "dist") return { ...l, col: a < 1 ? GOOD : a < 3 ? FAIR : POOR, label: `${e.d.toFixed(1)} m${a < 1 ? "" : `, fits ${m.toFixed(1)}`}` };
      return { ...l, cls: a > 3 ? " bad" : "" };
    });
  }
  function render() {
    const s = svg();
    if (!s || !el("map-d").open) return;
    W = s.clientWidth || 300; H = s.clientHeight || 300;
    const pl = places();
    checkOrigin(pl);
    const ids = nodes(pl), es = edges(ids, pl);
    solve(ids, pl, es);
    fillPick(ids);
    if (view.fit) fit(ids);
    const name = id => { const b = buttons.get(id); return b ? b.label() : hex4(id); };
    let out = tiles();
    // Scale bar: 10, 20, 50 or 100 m, whichever is about 80 px.
    const p10 = 10 ** Math.floor(Math.log10(60 / view.scale)), bar = [1, 2, 5, 10].map(k => k * p10).find(m => m * view.scale > 60);
    out += `<circle cx="${sx(0)}" cy="${sy(0)}" r="3" fill="none" stroke="#fff" stroke-width="1.5" opacity=".7"><title>The map's origin</title></circle>`;
    out += `<g class="mbar"><line x1="10" y1="${H - 12}" x2="${10 + bar * view.scale}" y2="${H - 12}"/><text x="10" y="${H - 18}">${bar < 1000 ? `${bar} m` : `${bar / 1000} km`}</text></g>`;
    let labels = "";  // (over the devices, under the nodes)
    for (const l of links(ids, es, name)) {
      const a = pos.get(l.i), b = pos.get(l.j), x1 = sx(a.x), y1 = sy(a.y), x2 = sx(b.x), y2 = sy(b.y);
      out += `<line class="${l.col ? "mlink" : "mrange" + l.cls}"${l.col ? ` style="stroke:${l.col}"` : ""} x1="${x1}" y1="${y1}" x2="${x2}" y2="${y2}"><title>${escHtml(l.title)}</title></line>`;
      if (l.label && (sel === null || l.i === sel || l.j === sel)) labels += `<text class="mlinkl" x="${(x1 + x2) / 2}" y="${(y1 + y2) / 2 + 4}">${escHtml(l.label)}</text>`;
    }
    const dd = drawDevices(name);
    out += (dd.under || "") + labels;
    for (const id of ids) {
      const p = pos.get(id), q = pl.get(id) || { mode: PLACE_FREE, flags: 0 }, x = sx(p.x), y = sy(p.y);
      // Filled with its owner's colour (as its own settings have them), light grey uncaptured, dark not heard from.
      const b = buttons.get(id), st = b && b.live() && b.cfg ? b.state : null;
      const fill = !st ? "#555" : st.won ? b.cfg.colour[st.winner] : st.owner >= 0 ? b.cfg.colour[st.owner] : "#ddd";
      const f = `style="fill:${fill}"`;
      const shape = q.mode === PLACE_LOCKED ? `<rect x="${x - 7}" y="${y - 7}" width="14" height="14" ${f}/>`
        : q.mode === PLACE_MOBILE ? `<path d="M${x} ${y - 9}L${x + 9} ${y}L${x} ${y + 9}L${x - 9} ${y}Z" ${f}/>` : `<circle cx="${x}" cy="${y}" r="8" ${f}/>`;
      // Being held (taking it): a ring filling clockwise in the colour of the team taking it, as in the overview. Pressed
      // but not taking it (locked out, paused, won, or already taken and still held): a thin white one, to see which it is.
      let ring = "";
      if (st && st.held && st.holdStage === 0 && !st.won && !st.gamePaused && st.target >= 0) {
        const fr = Math.min(1, st.heldMs / b.cfg.holdMs), c = 2 * Math.PI * 13;
        ring = `<circle class="mring" cx="${x}" cy="${y}" r="13"/><circle class="mring" cx="${x}" cy="${y}" r="13" transform="rotate(-90 ${x} ${y})"
          style="stroke:${b.cfg.colour[st.target]}" stroke-dasharray="${(fr * c).toFixed(1)} ${c.toFixed(1)}"/>`;
      } else if (b && b.tapped()) ring = `<circle cx="${x}" cy="${y}" r="12" style="fill:none;stroke:#fff;stroke-width:1.5"/>`;
      out += `<g class="mnode${id === sel ? " sel" : ""}${q.flags & CAN_FTM ? "" : " noftm"}" data-id="${id}"><circle class="mhit" cx="${x}" cy="${y}" r="20"/>${ring}${shape}<text x="${x + 11}" y="${y + 4}">${escHtml(name(id))}</text></g>`;
    }
    out += dd.over || "";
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
      : sack ? `trackers' levels: ${Math.max(0, Math.ceil((sack.until - performance.now()) / 1000))} s`
      : ids.length ? `${ids.length} nodes, ${es.length} ranges` : "";
    if (el("map-look").value !== look) el("map-look").value = look;
    el("map-sat").textContent = sat ? "Satellite: on" : "Satellite: off";
    const o = frameRef(), ot = `Origin ${o.lat.toFixed(3)}, ${o.lon.toFixed(3)} (${origin ? origin.how : "field: not set yet"})`;
    if (el("map-origin").textContent !== ot) el("map-origin").textContent = ot;
    renderSel(pl);
  }
  function renderSel(pl) {
    const box = el("map-sel");
    if (selDev !== null) {
      const d = loc.res.get(selDev), name = id => { const b = buttons.get(id); return b ? b.label() : hex4(id); };
      const rd = d ? d.seen.filter(x => x[2] < 10000).sort((a, b) => b[1] - a[1]).map(([n, dbm, age]) => `${escHtml(name(n))} ${dbm} dBm${age > 2500 ? ` (${Math.round(age / 1000)} s)` : ""}`) : [];
      const html = `<b>${DEV_KIND[d ? d.kind : 0] || "Device"}</b> <code>${escHtml(selDev)}</code>` + (d ? `: give or take ${d.sd.toFixed(0)} m` +
        `${Math.abs(d.off) >= 0.05 ? `, its level ${d.off > 0 ? "+" : ""}${d.off.toFixed(1)} dB` : ""}` : " (not heard lately)") +
        `<div class="note">${rd.join(" · ") || "No readings in the last 10 s."}${d && d.missed.length ? ` Missed by: ${d.missed.map(n => escHtml(name(n))).join(", ")}.` : ""}</div>`;
      if (box.dataset.key !== html) { box.dataset.key = html; box.innerHTML = html; }
      return;
    }
    if (sel === null) { box.innerHTML = '<span class="note">Tap a node for its place. Drag one to move it: the layout carries on from there.</span>'; return; }
    const b = buttons.get(sel), q = pl.get(sel) || { mode: PLACE_FREE, flags: 0 };
    const rs = [...ranges.values()].filter(r => r.a === sel || r.b === sel).sort((a, c) => c.tried - a.tried).slice(0, 8)
      .map(r => { const o = r.a === sel ? r.b : r.a, ob = buttons.get(o); return `${escHtml(ob ? ob.label() : hex4(o))} ${r.cm === null ? "no answer" : (r.cm / 100).toFixed(1) + " m" + (r.fails ? ` (${r.fails} missed since)` : "")}`; });
    const key = `${q.mode}|${ftmOff(sel)}|${sel}|${rs.join()}`;
    if (box.dataset.key === key) return;
    box.dataset.key = key;
    box.innerHTML = `<b>${escHtml(b ? b.label() : hex4(sel))}</b> ${["free", "locked", "mobile"][q.mode] || ""}${q.flags & CAN_FTM ? `, FTM offset ${ftmOff(sel).toFixed(1)} m` : " (doesn't range)"}
      <div class="row"><button data-place="identify">Identify</button><button data-place="free">Free</button><button data-place="mobile">Mobile</button>
      <button data-place="here">Lock</button><button data-place="gps">Lock at my position</button></div>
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
  // A location fix: this phone's dot (it only ever stays in this page, and in the recording as metres from the origin).
  function onFix(c) {
    me = { lat: c.latitude, lon: c.longitude, acc: c.accuracy, at: Date.now() };
    if (c.heading !== null && c.heading !== undefined && !isNaN(c.heading) && c.speed > 1 && !compass) heading = c.heading;
  }
  // Following the location while the map is open (and the browser allows it).
  function watch(on) {
    if (!navigator.geolocation) return;
    if (on && watchId === null) watchId = navigator.geolocation.watchPosition(p => { onFix(p.coords); recFix(p); render(); }, () => {}, { enableHighAccuracy: true, maximumAge: 5000 });
    else if (!on && watchId !== null) { navigator.geolocation.clearWatch(watchId); watchId = null; }
  }
  // Followed while the map is open, and while what the page receives is being recorded (Logs), with a node connected.
  const wanted = () => perm === "granted" && (el("map-d").open || (typeof rec !== "undefined" && rec.on() && net.up().length > 0));
  // Into the recording (slog.js), to compare the map with where this phone really was: each location, and the way it
  // faces and is tilted, when that changes. Metres from the map's origin, never latitude and longitude, and nothing when
  // the origin isn't set or is far off (o: when it was set, as moving it moves the metres).
  const r1 = v => typeof v === "number" && isFinite(v) ? Math.round(v * 10) / 10 : null;
  function recFix(p) {
    if (typeof rec === "undefined" || !origin) return;
    const c = p.coords, q = toXY(c.latitude, c.longitude);
    if (Math.hypot(q.x, q.y) > FAR_KM * 1000) return;
    rec.note({ k: "gps", t: p.timestamp, x: r1(q.x), y: r1(q.y), acc: r1(c.accuracy), alt: r1(c.altitude), altAcc: r1(c.altitudeAccuracy),
      course: r1(c.heading), speed: r1(c.speed), o: origin.at });
  }
  let faced = null;
  function recFace(e) {
    const t = performance.now();
    if (typeof rec === "undefined" || watchId === null || heading === null || faced && (t - faced.t < 1000 || Math.abs((heading - faced.h + 540) % 360 - 180) < 5 && t - faced.t < 30000)) return;
    faced = { t, h: heading };
    rec.note({ k: "face", deg: r1(heading), beta: r1(e.beta), gamma: r1(e.gamma) });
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
    recFace(e);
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
    perm = "granted";
    watch(wanted());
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
        const ph = { lat: c.latitude, lon: c.longitude };
        if (!nearEnough(sel, toXY(ph.lat, ph.lon))) {
          if (origin && nearThings(ph, places())) return alert("That's over 2 km from the map's origin and from every other node. Place one in between first.");
          setOrigin(originFor(ph, new Map()));
        }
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
      const apply = () => { perm = st.state; watch(wanted()); render(); };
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
  function calMs(n) {
    const slot = 8000 + Math.ceil((700 + 100 * (n - 1)) / 1000) * 1000;
    return (2 * n + 1) * slot;
  }

  // The nodes that are here now, moved to where this phone is: as they lie to each other, or in a ring round it when
  // that's no use (old places far apart). Locked ones stay locked, at the new place.
  async function bringHere() {
    let c;
    try { c = await askLocation(); } catch (e) { return alert("No location: " + e.message); }
    const pl = places(), ids = nodes(pl).filter(id => { const b = buttons.get(id); return b && b.live(); });
    if (!ids.length) return alert("No nodes heard now. Connect to one first.");
    if (!confirm(`Put ${ids.length === 1 ? "the node" : `all ${ids.length} nodes`} heard now around where you are, on every node's own record too?`)) return;
    // The origin first, always: places kept from one that's elsewhere would say how far away that is.
    setOrigin(originFor({ lat: c.latitude, lon: c.longitude }, new Map()));
    const m = toXY(c.latitude, c.longitude), at = new Map(ids.map(id => [id, pos.get(id) || (pl.get(id) || {}).pos || null]));
    const mid = middle([...at.values()].filter(Boolean));
    const ring = [...at.values()].some(p => !p || Math.hypot(p.x - mid.x, p.y - mid.y) > 500);
    ids.forEach((id, k) => {
      const a = 2 * Math.PI * k / ids.length, p = at.get(id);
      const q = ring ? { x: m.x + 10 * Math.sin(a), y: m.y + 10 * Math.cos(a) } : { x: p.x - mid.x + m.x, y: p.y - mid.y + m.y };
      pos.set(id, q); sol.set(id, { ...q });
      heldAt.set(id, { ...q, until: performance.now() + 60000 });
      setPlace(id, (pl.get(id) || {}).mode || PLACE_FREE, q);
    });
    if (!view.fit) view = { ...view, cx: m.x, cy: m.y };  // (there, at the zoom it has)
    render();
  }
  async function showMe() {
    if (!me) try { await askLocation(); } catch (e) { return alert("No location: " + e.message); }
    const p = toXY(me.lat, me.lon);
    view = { ...view, cx: p.x, cy: p.y, fit: false };
    render();
  }
  // Every node on the map by name, to select one that can't be tapped.
  function fillPick(ids) {
    const e = el("map-node"), opts = ids.map(id => { const b = buttons.get(id); return [id, (b ? b.label() : hex4(id)) + (b && b.live() ? "" : " (not heard)")]; });
    const key = JSON.stringify(opts);
    if (e.dataset.key !== key) { e.dataset.key = key; e.replaceChildren(new Option("Select a node…", ""), ...opts.map(([id, n]) => new Option(n, id))); }
    const v = sel === null ? "" : String(sel);
    if (e.value !== v && document.activeElement !== e) e.value = v;
  }

  // ---- pointer: pan, pinch, drag a node ----------------------------------------------------------------
  const ptrs = new Map();
  let drag = null;  // {id, moved} or {pan}
  function local(e) { const r = svg().getBoundingClientRect(); return { x: e.clientX - r.left, y: e.clientY - r.top }; }
  function down(e) {
    const p = local(e);
    ptrs.set(e.pointerId, p);
    svg().setPointerCapture(e.pointerId);
    const g = e.target.closest && e.target.closest(".mnode"), dg = !g && e.target.closest && e.target.closest(".mdevg");
    if (ptrs.size === 1) drag = g ? { id: +g.dataset.id, start: p, moved: false } : { pan: true, start: p, cx: view.cx, cy: view.cy, dev: dg ? dg.dataset.key : null };
    else drag = { pinch: true, d: dist(), scale: view.scale };
  }
  const dist = () => { const [a, b] = [...ptrs.values()]; return Math.hypot(a.x - b.x, a.y - b.y) || 1; };
  function move(e) {
    if (!ptrs.has(e.pointerId) || !drag) return;
    const p = local(e);
    ptrs.set(e.pointerId, p);
    if (drag.pinch && ptrs.size === 2) { view.scale = Math.max(MIN_SCALE, Math.min(200, drag.scale * dist() / drag.d)); view.fit = false; render(); return; }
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
    if (d && d.pan && !d.moved && d.dev) { selDev = selDev === d.dev ? null : d.dev; sel = null; loc.heat = null; render(); return; }
    if (d && d.pan && !d.moved && selDev !== null) { selDev = null; render(); return; }
    if (!d || d.id === undefined) return;
    if (!d.moved) { sel = sel === d.id ? null : d.id; selDev = null; render(); return; }
    // Dropped: the layout carries on from there (to pop a folded part the right way round). A locked node stays
    // locked, at the new place.
    const h = heldAt.get(d.id);
    if (!h) return;
    if (!nearEnough(d.id, h)) {
      heldAt.delete(d.id); sol.delete(d.id); pos.delete(d.id);
      return alert("That's over 2 km from the map's origin and from every other node. To set up somewhere else, use My location (the origin), or Bring nodes here.");
    }
    if ((places().get(d.id) || {}).mode === PLACE_LOCKED) {
      setPlace(d.id, PLACE_LOCKED, { x: h.x, y: h.y });
      h.until = performance.now() + 60000;
    } else heldAt.delete(d.id);
  }
  function wheel(e) {
    e.preventDefault();
    const p = local(e), x = mx(p.x), y = my(p.y);
    view.scale = Math.max(MIN_SCALE, Math.min(200, view.scale * (e.deltaY < 0 ? 1.2 : 1 / 1.2)));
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
    el("map-me").addEventListener("click", showMe);
    el("map-bring").addEventListener("click", bringHere);
    el("map-node").addEventListener("change", () => {
      const v = el("map-node").value, p = v && pos.get(+v);
      sel = v ? +v : null; selDev = null;
      if (p) view = { ...view, cx: p.x, cy: p.y, fit: false };
      el("map-node").blur();
      render();
    });
    el("map-rot").addEventListener("click", () => transform((x, y) => { const a = Math.PI / 12; return { x: x * Math.cos(a) - y * Math.sin(a), y: x * Math.sin(a) + y * Math.cos(a) }; }));
    el("map-flip").addEventListener("click", () => transform((x, y) => ({ x: -x, y })));
    el("map-save").addEventListener("click", saveLayout);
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
    el("map-look").addEventListener("change", () => { look = el("map-look").value; lsSet("mapLook", look); render(); });
    el("map-link").value = linkMode;
    if (!el("map-link").value) el("map-link").value = linkMode = "plain";
    el("map-link").addEventListener("change", () => { linkMode = el("map-link").value; lsSet("mapLink", linkMode); render(); });
    el("loc-sack").addEventListener("click", sackStart);
    el("loc-set").addEventListener("change", setChanged);
    el("loc-def").addEventListener("click", () => { if (confirm("Back to the default settings (and no node offsets)?")) { lsSet(LOC_SET, {}); setUi(); } });
    el("loc-lvclear").addEventListener("click", () => { if (confirm("Forget every tracker's level (from the sack calibration)?")) lsSet(LEVELS, {}); });
    el("loc-file").addEventListener("change", e => { loadLogs([...e.target.files]); });
    el("loc-run").addEventListener("click", runReplay);
    el("loc-fit").addEventListener("click", fitField);
    el("loc-out").addEventListener("click", e => { if (e.target.id === "loc-use") useFit(true); else if (e.target.id === "loc-use-nog") useFit(false); });
    setUi();
    locStart();
    setInterval(() => { if (el("map-d").open) locTick(); else { devices.takeObs(); if (sack) sack = null; } }, 1000);
    const off = el("map-offset");
    off.value = offsetM;
    off.addEventListener("change", () => { offsetM = +off.value || 0; lsSet("mapOffset", offsetM); render(); });
    el("map-d").addEventListener("toggle", () => { watch(wanted()); render(); });
    const rp = el("rec-pos");
    rp.checked = ls("recPos", true);
    rp.addEventListener("change", () => lsSet("recPos", rp.checked));
    setInterval(() => watch(wanted()), 1000);
    addEventListener("deviceorientationabsolute", onOrient);
    checkPerm();
    setInterval(render, 200);  // (5 a second: devices ease between places)
  }
  init();
  return { onRangeItem, onRanges, askRanges, places, render, loc, locSet, levels, LOC_SET, pos, nodes: () => nodes(places()) };
})();

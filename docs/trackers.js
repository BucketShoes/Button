// Tracker sighting logs (design/trackers.md, pieces 5 and 6): downloaded from a button, saved as a file, and
// decoded and drawn here. The sector and frame format is in src/track.h; the notifications are in src/track.c
// ("download"). A saved file is the button's sectors with a header ("TRKD"):
//   0 "TRKD"  4 u16 version (1)  6 u16 node id  8 u32 the open sector (0 none)  12 u32 its bits written
//   16 i64 network ms and 24 i64 uptime ms at the end of the download  32 i64 this phone's clock (ms) then
//   40 u32 sectors  44 u32 sector size  48 the sectors, oldest first, erased bytes (0xFF) where none were sent.
"use strict";
const TRK = (() => {
  const FILE_HDR = 48, SECTOR_MAGIC = 0x314B5254, FLAG_BUTTON = 1;
  const COMPANY = { 0x004C: "Apple", 0x0006: "Microsoft", 0x00E0: "Google", 0x0075: "Samsung", 0x0157: "Huami",
                    0x02E5: "Espressif", 0x0059: "Nordic", 0x038F: "Xiaomi", 0x0087: "Garmin", 0x0171: "Amazon" };
  const hex = (v, n) => v.toString(16).toUpperCase().padStart(n, "0");

  // ---- receiving a download ----------------------------------------------------------------
  // Feed it each notification (a DataView); `done` resolves with the file's bytes at the end.
  function receiver(progress) {
    let info = null, sectors = new Map(), got = 0, ok, fail, timer;
    const done = new Promise((a, b) => { ok = a; fail = b; });
    const idle = () => { clearTimeout(timer); timer = setTimeout(() => fail(new Error("the button stopped sending")), 15000); };
    idle();
    function onValue(dv) {
      idle();
      const t = dv.getUint8(0);
      if (t === 0) {
        info = { node: dv.getUint16(2, true), oldest: dv.getUint32(4, true), newest: dv.getUint32(8, true),
                 size: dv.getUint16(12, true), todo: dv.getUint32(14, true) };
        progress && progress(0, info.todo);
      } else if (t === 1 && info) {
        const seq = dv.getUint32(1, true), off = dv.getUint16(5, true);
        let s = sectors.get(seq);
        if (!s) { s = new Uint8Array(info.size).fill(0xFF); sectors.set(seq, s); progress && progress(sectors.size, info.todo); }
        const data = new Uint8Array(dv.buffer, dv.byteOffset + 7, dv.byteLength - 7);
        s.set(data.subarray(0, Math.max(0, info.size - off)), off);
        got += data.length;
      } else if (t === 2 && info) {
        clearTimeout(timer);
        const seqs = [...sectors.keys()].sort((a, b) => a - b);
        const out = new Uint8Array(FILE_HDR + seqs.length * info.size);
        const o = new DataView(out.buffer);
        out.set([0x54, 0x52, 0x4B, 0x44]);  // "TRKD"
        o.setUint16(4, 1, true);
        o.setUint16(6, info.node, true);
        o.setUint32(8, dv.getUint32(1, true), true);
        o.setUint32(12, dv.getUint32(5, true), true);
        o.setBigInt64(16, dv.getBigInt64(9, true), true);
        o.setBigInt64(24, dv.getBigInt64(17, true), true);
        o.setBigInt64(32, BigInt(Date.now()), true);
        o.setUint32(40, seqs.length, true);
        o.setUint32(44, info.size, true);
        seqs.forEach((q, i) => out.set(sectors.get(q), FILE_HDR + i * info.size));
        ok({ bytes: out, sent: got });
      }
    }
    return { onValue, done, stop: () => clearTimeout(timer) };
  }

  // ---- decoding -------------------------------------------------------------------------------

  function desc(rd) {
    const a = [];
    for (let i = 0; i < 6; i++) a.push(rd(8));
    const d = { a, atype: rd(8), props: rd(8) };
    d.company = rd(8) | rd(8) << 8;
    d.uuid16 = rd(8) | rd(8) << 8;
    d.flags = rd(8);
    const n = rd(8);
    let name = "";
    for (let i = 0; i < n; i++) name += String.fromCharCode(rd(8));
    d.name = name;
    d.key = a.slice().reverse().map(v => hex(v, 2)).join(":") + (d.atype ? "" : " (public)");
    return d;
  }

  function parseSector(b) {
    const v = new DataView(b.buffer, b.byteOffset, b.byteLength);
    if (v.getUint32(0, true) !== SECTOR_MAGIC) return null;
    const s = { seq: v.getUint32(4, true), net: Number(v.getBigInt64(8, true)), up: Number(v.getBigInt64(16, true)),
                frameMs: v.getUint16(24, true), format: v.getUint8(26), period: v.getUint8(27) & 15,
                cont: !!(v.getUint8(27) & 0x10), prevFrac: v.getUint8(28), itvl: v.getUint16(30, true),
                win: v.getUint16(32, true), n: v.getUint16(34, true), hlen: v.getUint16(36, true),
                node: v.getUint16(38, true), bytes: b, set: [] };
    let p = 40;
    const rd = () => b[p++];
    for (let i = 0; i < s.n; i++) s.set.push(desc(rd));
    if (p !== s.hlen) return null;
    return s;
  }

  // One file: { node, wall, netEnd, nodes: Map key -> { d, hits: [[t, rssi, multi]] }, frames: [[t, frac]] }.
  // t is network ms. frac is the scan fraction (0-100) where the frame has one, else undefined.
  function decode(bytes) {
    const v = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
    if (bytes.length < FILE_HDR || String.fromCharCode(...bytes.subarray(0, 4)) !== "TRKD") throw new Error("not a tracker log");
    const f = { node: v.getUint16(6, true), openSeq: v.getUint32(8, true), openBits: v.getUint32(12, true),
                netEnd: Number(v.getBigInt64(16, true)), upEnd: Number(v.getBigInt64(24, true)),
                wall: Number(v.getBigInt64(32, true)), nodes: new Map(), frames: [], runs: 0, sectors: 0 };
    const count = v.getUint32(40, true), size = v.getUint32(44, true);
    const secs = [];
    for (let i = 0; i < count; i++) {
      const s = parseSector(bytes.subarray(FILE_HDR + i * size, FILE_HDR + (i + 1) * size));
      if (s) secs.push(s);
    }
    secs.sort((a, b) => a.seq - b.seq);
    f.sectors = secs.length;
    for (let k = 0; k < secs.length; k++) {
      const s = secs[k], next = secs[k + 1] && secs[k + 1].seq === s.seq + 1 ? secs[k + 1] : null;
      // Where its frames end: the next sector's start (the same run: by uptime; a new run: by network time), its
      // erased tail reading as nothing seen until then. The open sector: what was written when it was sent. A
      // sector with neither (a gap in the ring after it): up to its last written byte.
      let limit = size * 8;
      if (s.seq === f.openSeq) limit = f.openBits;
      else if (!next) {
        let e = size;
        while (e > s.hlen && s.bytes[e - 1] === 0xFF) e--;
        limit = e * 8;
      }
      const most = next ? Math.round((next.cont ? next.up - s.up : next.net - s.net) / s.frameMs) : Infinity;
      if (!s.cont) f.runs++;
      decodeSector(f, s, limit, most);
    }
    return f;
  }

  // Erased flash reads as nothing heard, nothing added and no scan fraction, so a tail never changes the set. A
  // value that can't be written (an address type of 0xFF, a reserved RSSI) means the frame was cut short (a
  // reboot part way through a byte): that frame is dropped, and nothing after it in the sector was written.
  function decodeSector(f, s, limit, most) {
    const b = s.bytes;
    let pos = s.hlen * 8;
    const CUT = {};
    const bit = () => {
      if (pos >= limit) throw CUT;
      const x = (b[pos >> 3] >> (7 - (pos & 7))) & 1;
      pos++;
      return x;
    };
    const bits = n => { let x = 0; for (let i = 0; i < n; i++) x = x << 1 | bit(); return x; };
    const byte = () => { const y = bits(8); if ((y & 127) === 127) throw CUT; return y; };  // (a sighting: 127 reserved)
    const set = s.set.slice();
    const P = s.period <= 11 ? 1 << s.period : 0;
    for (let i = 0; i < most; i++) {
      const t = s.net + i * s.frameMs, hits = [];
      let frac;
      const leave = new Set(), adds = [];
      try {
        const heard = set.map(() => bit() === 0);
        if (bit() === 0) {
          const n = bits(5) + 1;
          for (let j = 0; j < n; j++) {
            const d = desc(() => bits(8));
            if (d.atype === 0xFF) throw CUT;
            const y = byte();
            if (!y) throw CUT;  // (a new node is heard)
            adds.push(d);
            hits.push([d, y]);
          }
        }
        set.forEach((d, j) => {
          if (!heard[j]) return;
          const y = byte();
          if (y) hits.push([d, y]); else leave.add(j);
        });
        if (P && (i + 1) % P === 0) {
          const p = bits(7);
          if (p <= 100) frac = p;  // (127: not written)
        }
      } catch (e) {
        if (e !== CUT) throw e;
        break;  // the end of what's written
      }
      f.frames.push([t, frac]);
      for (const [d, y] of hits) {
        let n = f.nodes.get(d.key);
        if (!n) f.nodes.set(d.key, n = { d, hits: [] });
        n.hits.push([t, -(y & 127), y >> 7]);
      }
      const keep = set.filter((d, j) => !leave.has(j));
      set.length = 0;
      set.push(...keep, ...adds);
    }
  }

  // ---- the view ------------------------------------------------------------------------------
  const logs = [];  // { label, f, bytes }
  let sel = null, root = null;

  function kind(d) {
    if (d.flags & FLAG_BUTTON) return "button";
    const c = COMPANY[d.company] || (d.company !== 0xFFFF ? "company " + hex(d.company, 4) : "");
    return [d.name && `"${d.name}"`, c, d.uuid16 ? "service " + hex(d.uuid16, 4) : ""].filter(Boolean).join(", ") || "?";
  }
  const wallOf = (log, t) => new Date(log.f.wall - (log.f.netEnd - t));
  const hm = dt => dt.toLocaleTimeString([], { hour: "2-digit", minute: "2-digit", second: "2-digit" });

  function add(bytes, label) {
    const f = decode(bytes);
    logs.push({ label: label || "Button-" + hex(f.node, 4), f, bytes });
    draw();
  }

  function save(log) {
    const d = new Date(log.f.wall), p = n => String(n).padStart(2, "0");
    const name = `trackers-${log.label.replace(/[^\w-]+/g, "_")}-${d.getFullYear()}${p(d.getMonth() + 1)}${p(d.getDate())}-${p(d.getHours())}${p(d.getMinutes())}.bin`;
    const a = document.createElement("a");
    a.href = URL.createObjectURL(new Blob([log.bytes], { type: "application/octet-stream" }));
    a.download = name;
    a.click();
    setTimeout(() => URL.revokeObjectURL(a.href), 10000);
  }

  function draw() {
    root = root || document.getElementById("trk-view");
    if (!root) return;
    const count = document.getElementById("trk-count");
    if (count) count.textContent = logs.length ? `(${logs.length})` : "";
    if (!logs.length) { root.innerHTML = ""; return; }
    // Every node, over every log: its hits per log, best RSSI, last heard.
    const all = new Map();
    logs.forEach((log, li) => {
      for (const [key, n] of log.f.nodes) {
        let a = all.get(key);
        if (!a) all.set(key, a = { key, d: n.d, per: logs.map(() => 0), best: -999, last: 0, lastLog: -1, total: 0 });
        a.per[li] += n.hits.length;
        a.total += n.hits.length;
        for (const [t, r] of n.hits) {
          if (r > a.best) a.best = r;
          if (t > a.last) { a.last = t; a.lastLog = li; }
        }
      }
    });
    const rows = [...all.values()].sort((a, b) => b.total - a.total);
    if (!sel || !all.has(sel)) sel = rows.length ? rows[0].key : null;
    const files = logs.map((log, i) => {
      const fr = log.f.frames, t0 = fr.length ? fr[0][0] : 0, t1 = fr.length ? fr[fr.length - 1][0] : 0;
      return `<div class="row trk-file"><b>${log.label}</b><span class="note">${fr.length ? `${hm(wallOf(log, t0))}–${hm(wallOf(log, t1))}, ` : ""}` +
        `${fr.length} frames in ${log.f.runs} run${log.f.runs === 1 ? "" : "s"}, ${log.f.sectors} sectors, ${log.f.nodes.size} devices</span>` +
        `<button data-save="${i}">Save</button></div>`;
    }).join("");
    const head = `<tr><th>Device</th><th>What</th>${logs.map(l => `<th>${l.label}</th>`).join("")}<th>Best</th><th>Last heard</th></tr>`;
    const body = rows.slice(0, 300).map(a =>
      `<tr data-key="${a.key}"${a.key === sel ? ' class="sel"' : ""}><td class="mono">${a.key}</td><td>${kind(a.d)}</td>` +
      a.per.map(n => `<td class="num">${n || ""}</td>`).join("") +
      `<td class="num">${a.best} dBm</td><td>${hm(wallOf(logs[a.lastLog], a.last))} at ${logs[a.lastLog].label}</td></tr>`).join("");
    root.innerHTML = files + `<div class="trk-chart">${chart(sel)}</div>` +
      `<div class="trk-tbl"><table><thead>${head}</thead><tbody>${body}</tbody></table></div>` +
      (rows.length > 300 ? `<p class="note">The 300 heard most of ${rows.length} are listed.</p>` : "");
    root.querySelectorAll("tr[data-key]").forEach(tr => tr.addEventListener("click", () => { sel = tr.dataset.key; draw(); }));
    root.querySelectorAll("[data-save]").forEach(b => b.addEventListener("click", () => save(logs[+b.dataset.save])));
  }

  // The selected device's RSSI against time, a band per log (the button that heard it), over the scan fraction.
  function chart(key) {
    if (!key) return "";
    let t0 = Infinity, t1 = -Infinity;
    for (const log of logs) for (const [t] of log.f.frames) { if (t < t0) t0 = t; if (t > t1) t1 = t; }
    if (!(t1 > t0)) return "";
    const W = 900, L = 90, R = 8, BAND = 70, TOP = 4, AX = 18, H = TOP + logs.length * BAND + AX;
    const x = t => L + (t - t0) / (t1 - t0) * (W - L - R);
    const RMAX = -30, RMIN = -105;
    let s = `<svg viewBox="0 0 ${W} ${H}" class="trk-svg">`;
    logs.forEach((log, i) => {
      const y0 = TOP + i * BAND, y = r => y0 + 4 + (RMAX - Math.max(RMIN, Math.min(RMAX, r))) / (RMAX - RMIN) * (BAND - 10);
      s += `<rect x="${L}" y="${y0}" width="${W - L - R}" height="${BAND - 2}" class="trk-band"/>`;
      // Scan fraction: a shade at the bottom of the band, its height the fraction (frames that carry one).
      let path = "";
      for (const [t, fr] of log.f.frames) if (fr !== undefined) path += `M${x(t).toFixed(1)} ${y0 + BAND - 2}v${(-fr / 100 * 10).toFixed(1)}`;
      if (path) s += `<path d="${path}" class="trk-frac"/>`;
      s += `<text x="4" y="${y0 + 14}" class="trk-lbl">${log.label}</text>`;
      for (const r of [-40, -60, -80, -100]) s += `<text x="${L - 4}" y="${y(r) + 3}" class="trk-ax" text-anchor="end">${r}</text>`;
      const n = log.f.nodes.get(key);
      if (n) for (const [t, r, multi] of n.hits)
        s += `<circle cx="${x(t).toFixed(1)}" cy="${y(r).toFixed(1)}" r="${multi ? 2.2 : 1.5}" class="trk-dot"/>`;
    });
    const ref = logs[0], span = t1 - t0, step = [60e3, 300e3, 900e3, 1800e3, 3600e3].find(v => span / v <= 10) || 7200e3;
    for (let t = Math.ceil(t0 / step) * step; t <= t1; t += step)
      s += `<text x="${x(t)}" y="${H - 4}" class="trk-ax" text-anchor="middle">${wallOf(ref, t).toLocaleTimeString([], { hour: "2-digit", minute: "2-digit" })}</text>`;
    return s + "</svg>";
  }

  function clear() { logs.length = 0; sel = null; draw(); }

  return { receiver, decode, add, clear, save, logs, draw };
})();

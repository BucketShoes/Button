// Logs (design/logging.md):
//  - slog: a button's scan log (src/slog.c), downloaded over a direct link, saved as a file; and turned into CSV
//    (readings, and the rest) from such a file;
//  - rec: everything this page receives, recorded as it comes (IndexedDB), saved as a file.
"use strict";
const F_SLOGREQ = 13, F_SLOG = 14;

const slog = (() => {
  // The downloads going: one per direct link (each button serves its own on each link), as many at once as are asked.
  // A job: {link, b, info, after, sectors: [Uint8Array], cur: {seq, parts: Map(off -> bytes)}, status}
  const jobs = new Map();
  const SECTOR_HDR = 16;  // (versions 1 and 2; 24 from version 3, with the sector's start on network time)
  const hdrLen = (u, s) => u[s + 14] >= 3 ? 24 : SECTOR_HDR;
  // Version 3 (2026-12-24): spans follow the radio schedule, from a SYNC record (src/slog.h): its schedule, and the
  // span that net is in (or the next, if net is in a window) as [start, end], as ftm.c's span_of.
  const EPOCH = 2 ** 24;
  const syncOf = (u, dv, r) => ({ phase: u[r + 4] & 3, passes: u[r + 4] & 4 ? 2 : 1, ok: !!(u[r + 4] & 8),
    per: dv.getUint16(r + 5, true) || 1000, periods: u[r + 7] || 1, k: u[r + 8] || 1, n: u[r + 9] });
  function spanOf(sc, net) {
    const ep = Math.floor(net / EPOCH) * EPOCH, epEnd = ep + EPOCH;
    let a, e;
    if (!sc.ok) {
      a = ep + Math.floor((net - ep) / sc.per) * sc.per;
      return [a, Math.min(a + sc.per, epEnd)];
    }
    const m = sc.n + (sc.n & 1), w = 160 + sc.passes * (m - 1) * 100 + 0, l = sc.periods * sc.per, c = 600;
    const m0 = sc.phase === 2 ? 0 : c, less = sc.phase === 1 ? w : 0, p = m0 + sc.k * (l + w) - less;
    const cs = ep + Math.floor((net - ep) / p) * p, off = net - cs;
    if (sc.phase !== 2 && off < c) { a = cs; e = cs + c; }
    else {
      const rel = off - m0, slot = l + w, j = Math.min(Math.floor(rel / slot), sc.k - 1);
      const so = rel - j * slot, ts = cs + m0 + j * slot;
      if (so < l) { a = ts + Math.floor(so / sc.per) * sc.per; e = a + sc.per; }
      else {
        const nx = ts + l + w;
        if (j + 1 >= sc.k || nx >= cs + p) { a = cs + p; e = a + (sc.phase !== 2 ? c : sc.per); }
        else { a = nx; e = nx + sc.per; }
      }
    }
    if (a >= epEnd) return spanOf(sc, epEnd);
    return [a, Math.min(e, epEnd)];
  }
  // A SYNC's full time: the low 32 bits nearest the sector header's time (none: as they are).
  const syncTime = (dv, s, r) => {
    const low = dv.getUint32(r, true), h = Number(dv.getBigInt64(s + 16, true));
    return h < 0 ? low : h + ((low - (h >>> 0)) | 0);
  };

  function req(link, bytes) {
    const [f] = frame(F_SLOGREQ, bytes.length);
    f.set(bytes, 6);
    return link.write(f);
  }
  function status(job, t) { job.status = t; const s = job.b.el.querySelector(".slog-st"); if (s) s.textContent = t; }
  async function download(b) {
    const link = b.link();
    if (!link || !link.up) return alert("Download needs a direct connection to this button (its scan log isn't passed through the network).");
    if (jobs.has(link)) return alert(`${b.label()}'s download is already going.`);
    const job = { link, b, info: null, after: 0, sectors: [], cur: null, t0: performance.now(), timer: null, retries: 0 };
    jobs.set(link, job);
    link.fast("slog", true);  // (2M or 1M for the download, then back to Coded)
    status(job, "asking…");
    await req(link, [0]).catch(() => {});
    tickle(job);
  }
  // If nothing comes for a while, ask again (a lost frame), or give up.
  function tickle(job) {
    clearTimeout(job.timer);
    job.timer = setTimeout(() => {
      if (jobs.get(job.link) !== job) return;
      if (!job.link.up) return finish(job, "the link dropped");
      if (!job.info) req(job.link, [0]).catch(() => {});
      else askNext(job);
      if (++job.retries > 5) finish(job, "no answer");
      else tickle(job);
    }, 4000);
  }
  function askNext(job) {
    job.cur = { seq: null, parts: new Map() };
    const b = new Uint8Array(5);
    b[0] = 1;
    new DataView(b.buffer).setUint32(1, job.after, true);
    req(job.link, [...b]).catch(() => {});
  }
  function onFrame(link, dv) {
    const job = jobs.get(link);
    if (!job || dv.byteLength < 7) return;
    job.retries = 0;
    tickle(job);
    const k = dv.getUint8(6);
    if (k === 0 && !job.info) {
      job.info = { epoch: dv.getUint32(7, true), lo: dv.getUint32(11, true), hi: dv.getUint32(15, true), used: dv.getUint16(19, true), size: dv.getUint32(21, true) };
      if (!job.info.used) return finish(job, "the log is empty");
      status(job, `0 of ${job.info.used} sectors`);
      askNext(job);
    } else if (k === 1 && job.cur) {
      const seq = dv.getUint32(7, true), off = dv.getUint16(11, true);
      if (job.cur.seq === null) job.cur.seq = seq;
      if (seq === job.cur.seq) job.cur.parts.set(off, new Uint8Array(dv.buffer, dv.byteOffset + 13, dv.byteLength - 13).slice());
    } else if (k === 2 && job.cur) {
      const seq = dv.getUint32(7, true), len = dv.getUint16(11, true);
      const s = new Uint8Array(len);
      let have = 0;
      for (const [off, p] of job.cur.parts) { s.set(p.subarray(0, Math.max(0, len - off)), off); have += p.length; }
      if (have < len) { askNext(job); return; }  // (a frame went missing: the same sector again)
      job.sectors.push(s);
      job.after = seq;
      const kb = job.sectors.reduce((a, x) => a + x.length, 0) / 1024, secs = (performance.now() - job.t0) / 1000;
      status(job, `${job.sectors.length} of ${job.info.used} sectors, ${kb.toFixed(0)} KB, ${(kb / secs).toFixed(1)} KB/s`);
      askNext(job);
    } else if (k === 3) {
      finish(job, null);
    }
  }
  function finish(j, err) {
    if (jobs.get(j.link) === j) jobs.delete(j.link);
    clearTimeout(j.timer);
    j.link.fast("slog", false);
    const st = j.b.el.querySelector(".slog-st");
    if (err && !j.sectors.length) { if (st) st.textContent = err; return; }
    // The file: "SLOGFILE", u16 node, f64 wall-clock ms at the download (NaN: the network time wasn't known), u32
    // the network ms then (low 32 bits, as the page has it), then each sector as u16 length + its bytes.
    const total = 22 + j.sectors.reduce((a, s) => a + 2 + s.length, 0), out = new Uint8Array(total), dv = new DataView(out.buffer);
    out.set([..."SLOGFILE"].map(c => c.charCodeAt(0)));
    dv.setUint16(8, j.b.id, true);
    const nn = net.now();
    dv.setFloat64(10, nn === null ? NaN : Date.now(), true);
    dv.setUint32(18, nn || 0, true);
    let p = 22;
    for (const s of j.sectors) { dv.setUint16(p, s.length, true); out.set(s, p + 2); p += 2 + s.length; }
    const name = `scanlog-${hex4(j.b.id)}-${new Date().toISOString().slice(0, 16).replace(/[:T]/g, "")}.bin`;
    save(new Blob([out]), name);
    if (st) st.textContent = `saved ${name} (${(total / 1024).toFixed(0)} KB)${err ? ", cut short: " + err : ""}`;
  }
  function save(blob, name) {
    const a = document.createElement("a");
    a.href = URL.createObjectURL(blob);
    a.download = name;
    a.click();
    setTimeout(() => URL.revokeObjectURL(a.href), 10000);
  }

  // ---- reading a file -------------------------------------------------------------------------
  const KIND = ["unknown", "iTag", "button", "Apple", "Samsung", "Microsoft", "Google", "named"];
  // An RSSI bin (src/scan.c, scan_rssi_bin) as its range of dBm, loudest first.
  function bin(b) {
    if (b < 20) return [-(10 + 2 * b), -(11 + 2 * b)];
    if (b < 57) return [-(50 + b - 20), -(50 + b - 20)];
    return [-(87 + 2 * (b - 57)), -(88 + 2 * (b - 57))];
  }
  const COUNT = ["1", "2", "3-4", "5+"];
  // Parses a scan log file into readings and other rows (CSV text each).
  function parse(buf) {
    const u = new Uint8Array(buf), dv = new DataView(buf);
    if (String.fromCharCode(...u.subarray(0, 8)) !== "SLOGFILE") throw new Error("not a scan log file");
    const node = hex4(dv.getUint16(8, true)), wall = dv.getFloat64(10, true), net32 = dv.getUint32(18, true);
    const rd = ["time,net_ms,span_ms,slot,address,kind,company,name,rssi_hi,rssi_lo,adverts,listening_pct"], ev = ["time,net_ms,type,details"];
    const slots = new Map();
    // Local wall-clock time, from the offset the page had at the download (blank if it had none).
    // (Through the low 32 bits: the page keeps network time as u32. A log spans hours, well inside that.)
    const iso = t => {
      if (isNaN(wall)) return "";
      const w = wall + ((Number(BigInt.asUintN(32, BigInt(t))) - net32) | 0);
      return new Date(w).toLocaleString("sv").replace(" ", "T") + "." + String(Math.round(w) % 1000).padStart(3, "0");
    };
    let p = 22;
    while (p + 2 <= u.length) {
      const len = dv.getUint16(p, true), s = p + 2, end = s + len;
      p = end;
      if (len < SECTOR_HDR) continue;
      const v3 = u[s + 14] >= 3;
      let q = s + hdrLen(u, s), t = null, span = 1000, sc = null, last = null;
      if (v3) { const h = Number(dv.getBigInt64(s + 16, true)); ev.push(`${h < 0 ? "" : iso(h)},${h < 0 ? "" : h},sector,seq ${dv.getUint32(s + 4, true)}`); }
      while (q + 2 <= end && u[q] !== 0xff) {
        const type = u[q], n = u[q + 1], r = q + 2;
        q = r + n;
        if (q > end) break;
        if (type === 6 && n >= 12) {  // SYNC (version 3): the next span's start and the schedule
          t = syncTime(dv, s, r); sc = syncOf(u, dv, r);
          ev.push(`${iso(t)},${t},sync,${sc.ok ? `schedule: ${sc.n} nodes, ${sc.passes === 2 ? "both ways" : "one way"}, ${sc.periods} x ${sc.per} ms tracker periods, ${sc.k} per cycle, mesh scan ${["inserted", "in place of FTM", "in the tracker scan"][sc.phase]}, list sum ${dv.getUint16(r + 10, true).toString(16)}` : `no schedule, periods of ${sc.per} ms`}`);
        } else if (type === 2 && t !== null && sc) {  // SPAN (version 3): the schedule's span from t
          const t0 = t, [, e] = spanOf(sc, t);
          span = e - t0;
          t = spanOf(sc, e)[0];
          last = e;
          const pct = u[r], nb = u[r + 1];
          let v = r + 2 + nb;
          for (let i = 0; i < nb * 8; i++) {
            if (!(u[r + 2 + (i >> 3)] & 1 << (i & 7))) continue;
            const x = u[v++], [hi, lo] = bin(x >> 2), d = slots.get(i) || {};
            rd.push(`${iso(t0)},${t0},${span},${i},${d.addr || ""},${d.kind || ""},${d.company || ""},${d.name || ""},${hi},${lo},${COUNT[x & 3]},${pct}`);
          }
          if (!nb) ev.push(`${iso(t0)},${t0},quiet span,${span} ms listening ${pct}%`);
        } else if (type === 1 && n >= 12) {  // TIME: the next span's start, and from 2026-12-23 the spans' length (src/slog.h)
          t = Number(dv.getBigInt64(r, true));
          span = n >= 14 ? dv.getUint16(r + 12, true) : 1000;
          ev.push(`${iso(t)},${t},time,uptime ${dv.getUint32(r + 8, true)} ms, spans ${span} ms`);
        } else if (type === 2 && t !== null) {  // SPAN (called SEC until 2026-12-23): the length the TIME gave
          const t0 = t;
          t += span;
          const pct = u[r], nb = u[r + 1];
          let v = r + 2 + nb;
          for (let i = 0; i < nb * 8; i++) {
            if (!(u[r + 2 + (i >> 3)] & 1 << (i & 7))) continue;
            const x = u[v++], [hi, lo] = bin(x >> 2), d = slots.get(i) || {};
            rd.push(`${iso(t0)},${t0},${span},${i},${d.addr || ""},${d.kind || ""},${d.company || ""},${d.name || ""},${hi},${lo},${COUNT[x & 3]},${pct}`);
          }
          if (!nb) ev.push(`${iso(t0)},${t0},quiet span,${span} ms listening ${pct}%`);
        } else if (type === 3 && n >= 11) {  // SLOT
          const addr = [...u.subarray(r + 2, r + 8)].reverse().map(x => x.toString(16).padStart(2, "0")).join(":");
          const c = dv.getUint16(r + 8, true), nm = new TextDecoder().decode(u.subarray(r + 11, r + 11 + u[r + 10])).replace(/[",\n\r]/g, " ");
          const d = { addr, kind: KIND[u[r + 1] >> 2] || u[r + 1] >> 2, company: c ? "0x" + (c === 0xffff ? 0 : c).toString(16).padStart(4, "0") : "", name: nm };
          slots.set(u[r], d);
          const iv = n > 11 + u[r + 10] ? Locate.ivMs(u[r + 11 + u[r + 10]]) : 0;  // (from 2026-12-09)
          ev.push(`${t === null ? "" : iso(t)},${t ?? ""},slot,${u[r]} ${addr} (type ${u[r + 1] & 3}) ${d.kind} ${d.company} ${nm}${iv ? ` every ${Math.round(iv)} ms` : ""}`);
        } else if (type === 4 && n >= 15) {  // FTM (slog_ftm_t: 15 bytes, 16 from 2026-12-14 with the round it was in;
          // version 3: timed by the window after the last span, from its end)
          if (v3) t = last ?? t;
          const g = o => dv.getUint16(r + o, true), x = n >= 16 ? u[r + 15] : 0;
          // (the test byte's meaning changed on 2026-12-14 at 15:00: src/slog.h)
          const round = !(x & 3) ? "" : (x & 3) === 3 ? ` slot${x >> 2 & 3 ? ` (call code ${x >> 2 & 3}: ${[0, 70, 100, 150][x >> 2 & 3]} ms after the window's start)` : ""}` : ` test ${(x & 3) === 1 ? "all at once" : `one at a time #${x >> 4}`} ask code ${x >> 2 & 3}` +
            ` (later: ${[x & 32 ? "-600 (from 16:15 +20)" : -1000, "-300 (from 16:15 +10-20)", "-100 (from 16:15 +50-70)", "20 (from 16:15 +100)"][x >> 2 & 3]} ms after the AP came up, beacons ${[1000, 300, 100, 100][x >> 4 & 3]} TU)`;
          ev.push(`${t === null ? "" : iso(t)},${t ?? ""},ftm,to ${hex4(g(0))} status ${u[r + 2]}${u[r + 2] === 0xfe ? " (no result in its turn)" : ""} ` +
            `${g(3) === 0xffff ? "-" : g(3)} cm rtt ${g(5)}/${g(7)} ns frames ${u[r + 9]} valid ${u[r + 10]} rssi ${dv.getInt8(r + 11)} spread ${u[r + 12] * 5} cm ${g(13)} ms${round}`);
        } else if (type === 7) {  // FRAMES: each frame of the FTM session before it (from 2026-12-30)
          const fr = [];
          for (let k = 2; k + 5 <= n; k += 5) { const ps = u[r + k + 2] | u[r + k + 3] << 8 | u[r + k + 4] << 16; fr.push(ps === 0xffffff ? "-" : `${(ps / 1000).toFixed(2)} ns ${dv.getInt8(r + k + 1)} dBm`); }
          ev.push(`${t === null ? "" : iso(t)},${t ?? ""},ftm frames,to ${hex4(dv.getUint16(r, true))} ${fr.join(" / ")}`);
        } else if (type === 5) {  // LINKS
          const ls = [];
          for (let k = 0; k + 4 <= n; k += 4) ls.push(`${hex4(dv.getUint16(r + k, true))} ${dv.getInt8(r + k + 2)} dBm ${["", "1M", "2M", "Coded"][u[r + k + 3]] || u[r + k + 3]}`);
          ev.push(`${t === null ? "" : iso(t)},${t ?? ""},links,${ls.join(" / ")}`);
        }
      }
    }
    return { node, readings: rd.join("\n"), events: ev.join("\n") };
  }
  // For replaying (map.js): what a scan log's button heard, span by span, as the map's locating takes reports:
  // [{node, t (network ms), cov (0-1), period (s), heard: [[key, dbm, count code, interval ms, kind]]}].
  const keyOf = (u, o) => [5, 4, 3, 2, 1, 0].map(k => u[o + k].toString(16).toUpperCase().padStart(2, "0")).join(":");
  function readLog(buf) {
    const u = new Uint8Array(buf), dv = new DataView(buf);
    const node = dv.getUint16(8, true), out = [], slots = new Map();
    let p = 22;
    while (p + 2 <= u.length) {
      const len = dv.getUint16(p, true), s0 = p + 2, end = s0 + len;
      p = end;
      if (len < SECTOR_HDR) continue;
      let q = s0 + hdrLen(u, s0), t = null, span = 1000, sc = null;
      while (q + 2 <= end && u[q] !== 0xff) {
        const type = u[q], n = u[q + 1], r = q + 2;
        q = r + n;
        if (q > end) break;
        if (type === 6 && n >= 12) { t = syncTime(dv, s0, r); sc = syncOf(u, dv, r); }
        else if (type === 2 && t !== null && sc) {  // (version 3: the schedule's span from t)
          const t0 = t, [, e] = spanOf(sc, t), nb = u[r + 1], heard = [];
          t = spanOf(sc, e)[0];
          let v = r + 2 + nb;
          for (let i = 0; i < nb * 8; i++) {
            if (!(u[r + 2 + (i >> 3)] & 1 << (i & 7))) continue;
            const x = u[v++], d = slots.get(i);
            if (d) heard.push([d.key, Locate.binDbm(x >> 2), x & 3, d.iv, d.kind]);
          }
          out.push({ node, t: t0, cov: u[r] / 100, period: (e - t0) / 1000, heard });
        }
        else if (type === 1 && n >= 12) { t = Number(dv.getBigInt64(r, true)); span = n >= 14 ? dv.getUint16(r + 12, true) : 1000; }
        else if (type === 3 && n >= 11) slots.set(u[r], { key: keyOf(u, r + 2), kind: u[r + 1] >> 2, iv: n > 11 + u[r + 10] ? Locate.ivMs(u[r + 11 + u[r + 10]]) : 0 });
        else if (type === 2 && t !== null) {  // (each the length its TIME gave: src/slog.h)
          t += span;
          const nb = u[r + 1], heard = [];
          let v = r + 2 + nb;
          for (let i = 0; i < nb * 8; i++) {
            if (!(u[r + 2 + (i >> 3)] & 1 << (i & 7))) continue;
            const x = u[v++], d = slots.get(i);
            if (d) heard.push([d.key, Locate.binDbm(x >> 2), x & 3, d.iv, d.kind]);
          }
          out.push({ node, t: t - span, cov: u[r] / 100, period: span / 1000, heard });
        }
      }
    }
    return out;
  }
  // The same from a page recording (rec, below): its scan frames' reports, timed by the phone's clock.
  function readRec(buf) {
    const u = new Uint8Array(buf), dv = new DataView(buf), out = [], names = new Map(), by = new Map();
    const nm = (origin, o, len) => {
      let m = names.get(origin);
      if (!m) names.set(origin, m = new Map());
      m.set(u[o], { key: keyOf(u, o + 2), kind: u[o + 1] >> 2, iv: len === 9 ? Locate.ivMs(u[o + 8]) : 0 });
    };
    for (let p = 8; p + 12 <= u.length;) {
      const wall = dv.getFloat64(p, true), n = dv.getUint16(p + 10, true), f = p + 12;
      p = f + n;
      if (p > u.length || n < 6) break;
      const type = u[f + 1];
      if (type === 10 || type === 15) {
        const len = type === 15 ? 9 : 8;
        for (let o = f + 8; o + len <= f + n; o += len) nm(dv.getUint16(f + 6, true), o, len);
      } else if (type === 7) {
        for (let o = f + 6; o < f + n;) {
          const ln = 1 + u[o];
          if (ln < 7 || o + ln > f + n) break;
          const origin = dv.getUint16(o + 1, true), kind = u[o + 6] >> 5, k = u[o + 6] & 31, t16 = dv.getUint16(o + 4, true);
          if (kind === 3) {
            const key = `${origin}/${t16}`, b7 = u[o + 7];
            let ob = by.get(key);
            if (!ob) { by.set(key, ob = { node: origin, t: wall, cov: Math.min(100, b7 & 127) / 100, period: 1, heard: [], miss: [], explicit: true }); out.push(ob); }
            let q = o + 8;
            for (let i = 0; i < k && q + 9 <= o + ln; i++, q += 9) nm(origin, q, 9);
            for (const [idx, v] of hitsEntries(dv, q, o + ln, !!(b7 & 128))) {
              const d = (names.get(origin) || new Map()).get(idx);
              if (!d) continue;
              if (v & 128) ob.heard.push([d.key, Locate.binDbm(v & 63), v & 64 ? 1 : 0, d.iv, d.kind]);
              else ob.miss.push([d.key, v & 127, d.iv, d.kind]);
            }
          } else if (kind === 0 || kind === 2) {
            const two = kind === 2, key = `${origin}/${t16}`;
            let ob = by.get(key);
            if (!ob) { by.set(key, ob = { node: origin, t: wall, cov: two ? Math.min(100, u[o + 7]) / 100 : null, period: 1, heard: [] }); out.push(ob); }
            let q = o + (two ? 8 : 7);
            for (let i = 0; i < k && q + (two ? 9 : 8) <= o + ln; i++, q += two ? 9 : 8) nm(origin, q, two ? 9 : 8);
            for (; q + 2 <= o + ln; q += 2) {
              const d = (names.get(origin) || new Map()).get(u[q]), v = u[q + 1];
              if (!d || (!two && !v)) continue;
              ob.heard.push(two ? [d.key, Locate.binDbm(v >> 2), v & 3, d.iv, d.kind] : [d.key, -(v & 127), v & 128 ? 1 : 0, 0, d.kind]);
            }
          }
          o += ln;
        }
      }
      if (by.size > 2000) by.clear();  // (only the latest periods can still be getting items)
    }
    return out;
  }
  async function toCsv(file) {
    try {
      const r = parse(await file.arrayBuffer()), base = file.name.replace(/\.bin$/i, "");
      save(new Blob([r.readings], { type: "text/csv" }), base + "-readings.csv");
      setTimeout(() => save(new Blob([r.events], { type: "text/csv" }), base + "-events.csv"), 500);
    } catch (e) { alert(e.message); }
  }
  return { download, onFrame, toCsv, parse, readLog, readRec, save, erase: b => { if (confirm(`Erase ${b.label()}'s scan log? It starts again (the old is no longer downloadable).`)) b.send(OP.LOG_ERASE); } };
})();

// Everything this page receives, as it comes (from any link), kept in IndexedDB until cleared: for replaying and
// tuning later. File: "PAGEREC1", then per frame: f64 wall-clock ms, u16 the link's button (0: not known yet),
// u16 length, the frame's bytes.
const rec = (() => {
  const KEY = "recOn";
  let on = (() => { try { return localStorage.getItem(KEY) !== "0"; } catch { return true; } })();
  let db = null, pend = [], bytes = 0;
  const open = () => db || (db = new Promise((ok, no) => {
    const r = indexedDB.open("pagerec", 1);
    r.onupgradeneeded = () => r.result.createObjectStore("chunks", { autoIncrement: true });
    r.onsuccess = () => ok(r.result);
    r.onerror = () => no(r.error);
  }));
  function add(link, dv) {
    if (!on) return;
    const b = new Uint8Array(dv.buffer, dv.byteOffset, dv.byteLength), e = new Uint8Array(12 + b.length), v = new DataView(e.buffer);
    v.setFloat64(0, Date.now(), true);
    v.setUint16(8, link.nodeId || 0, true);
    v.setUint16(10, b.length, true);
    e.set(b, 12);
    pend.push(e);
    bytes += e.length;
  }
  // This phone's own readings (map.js: where it is and which way it faces), as JSON in a frame of type 254 (the replay
  // skips it): u8 1, u8 254, u32 0, then the text. (On 2026-12-30 for a few hours: 16 bytes, u8 1, u8 254, i32 x, i32 y
  // in cm, u16 accuracy in 0.1 m, i16 heading in 0.1 degrees, u16 a number for the origin.)
  function note(o) {
    const j = new TextEncoder().encode(JSON.stringify(o)), b = new Uint8Array(6 + j.length);
    b[0] = 1; b[1] = 254;
    b.set(j, 6);
    add({}, new DataView(b.buffer));
  }
  // The chunks without those.
  const placeless = chunks => chunks.map(u => {
    const v = new DataView(u.buffer, u.byteOffset, u.byteLength), keep = [];
    for (let p = 0; p + 12 <= u.length;) { const n = 12 + v.getUint16(p + 10, true); if (u[p + 13] !== 254) keep.push(u.subarray(p, p + n)); p += n; }
    return new Blob(keep);
  });
  async function flush() {
    if (!pend.length) return;
    const n = pend.reduce((a, e) => a + e.length, 0), chunk = new Uint8Array(n);
    let p = 0;
    for (const e of pend) { chunk.set(e, p); p += e.length; }
    pend = [];
    try {
      const d = await open();
      d.transaction("chunks", "readwrite").objectStore("chunks").add(chunk);
    } catch (e) { console.warn("recording:", e.message); }
  }
  async function size() {
    try {
      const d = await open();
      return await new Promise(ok => {
        let n = 0;
        const c = d.transaction("chunks").objectStore("chunks").openCursor();
        c.onsuccess = () => { const x = c.result; if (!x) return ok(n); n += x.value.length; x.continue(); };
        c.onerror = () => ok(n);
      });
    } catch { return 0; }
  }
  // The chunks (about 5 s each, in order) from the time since on (0: all): read from the newest back, stopping at the
  // first that starts before it, which is cut to it frame by frame.
  async function chunksFrom(since) {
    await flush();
    const d = await open(), out = [];
    await new Promise((ok, no) => {
      const r = d.transaction("chunks").objectStore("chunks").openCursor(null, "prev");
      r.onerror = () => no(r.error);
      r.onsuccess = () => {
        const c = r.result;
        if (!c) return ok();
        const u = c.value, v = new DataView(u.buffer, u.byteOffset, u.byteLength);
        let p = 0;
        while (p + 12 <= u.length && v.getFloat64(p, true) < since) p += 12 + v.getUint16(p + 10, true);
        if (p < u.length) out.push(p ? u.slice(p) : u);
        if (p) return ok();
        c.continue();
      };
    });
    return out.reverse();
  }
  // What else a reader needs, as JSON in frames of type 255 at the end (the replay skips them): u8 1, u8 255, u16 part,
  // u16 parts, then up to 60000 bytes. The timeline's events of the last hours (0: all) and every node's latest settings
  // and place (they can be older), this browser's map settings (not the map's origin: it's a place on the earth), and
  // which version of the page is in its cache.
  async function extras(hours) {
    const st = { saved: Date.now(), hours, map: {}, caches: [], events: {}, notes: notes.list().filter(n => !hours || Math.max(n.t, n.u) >= Date.now() - hours * 3600e3) };
    for (const k of ["locateSet", "trackerLevels", "mapOffset"]) try { st.map[k] = JSON.parse(localStorage.getItem(k)); } catch {}
    try { st.caches = await caches.keys(); } catch {}
    const end = timeline.newestAll(), hex = b => Array.from(b, x => x.toString(16).padStart(2, "0")).join("");
    for (const [o, l] of timeline.ev) {
      const last = new Map();
      l.forEach((e, i) => { if (e.type === EV.SETTINGS || e.type === EV.PLACE) last.set(e.type, i); });
      const keep = new Set(last.values());
      st.events[o] = l.filter((e, i) => !hours || e.t >= end - hours * 3600e3 || keep.has(i)).map(e => [e.t, e.type, hex(e.d)]);
    }
    const b = new TextEncoder().encode(JSON.stringify(st)), N = 60000, parts = Math.ceil(b.length / N), out = [];
    for (let k = 0; k < parts; k++) {
      const body = b.subarray(k * N, (k + 1) * N), f = new Uint8Array(18 + body.length), v = new DataView(f.buffer);
      v.setFloat64(0, st.saved, true);
      v.setUint16(10, 6 + body.length, true);
      f[12] = 1; f[13] = 255;
      v.setUint16(14, k, true);
      v.setUint16(16, parts, true);
      f.set(body, 18);
      out.push(f);
    }
    return out;
  }
  async function saveFile() {
    const hours = +document.getElementById("rec-span").value, b = document.getElementById("rec-save"), el = document.getElementById("rec-size");
    b.disabled = true;
    el.textContent = "making the file…";
    try {
      let chunks = await chunksFrom(hours ? Date.now() - hours * 3600e3 : 0);
      if (!chunks.length) return alert(hours ? "Nothing recorded in that time." : "Nothing recorded yet.");
      if (!document.getElementById("rec-pos").checked) chunks = placeless(chunks);
      let blob = new Blob([new TextEncoder().encode("PAGEREC1"), ...chunks, ...await extras(hours)]), ext = ".bin";
      if (typeof CompressionStream !== "undefined") { blob = await new Response(blob.stream().pipeThrough(new CompressionStream("gzip"))).blob(); ext = ".bin.gz"; }
      slog.save(blob, `page-recording-${new Date().toISOString().slice(0, 16).replace(/[:T]/g, "")}${ext}`);
      el.textContent = `saved: ${(blob.size / 1048576).toFixed(1)} MB`;
    } catch (e) { alert(`Couldn't save the recording: ${e.message}`); }
    finally { b.disabled = false; if (el.textContent === "making the file…") show(); }
  }
  async function clear() {
    if (!confirm("Clear what this page has recorded?")) return;
    pend = [];
    const d = await open();
    d.transaction("chunks", "readwrite").objectStore("chunks").clear();
    show();
  }
  async function show() {
    const el = document.getElementById("rec-size");
    if (el) el.textContent = `${((await size()) / 1048576).toFixed(1)} MB recorded`;
  }
  function init() {
    const cb = document.getElementById("rec-on");
    if (!cb) return;
    cb.checked = on;
    cb.addEventListener("change", () => { on = cb.checked; try { localStorage.setItem(KEY, on ? "1" : "0"); } catch {} });
    document.getElementById("rec-save").addEventListener("click", saveFile);
    document.getElementById("rec-clear").addEventListener("click", clear);
    document.getElementById("slog-csv").addEventListener("change", e => { const f = e.target.files[0]; if (f) slog.toCsv(f); e.target.value = ""; });
    setInterval(flush, 5000);
    document.getElementById("logs-d").addEventListener("toggle", show);
    setInterval(() => { if (document.getElementById("logs-d").open) show(); }, 10000);
  }
  init();
  return { add, flush, saveFile, note, on: () => on };
})();

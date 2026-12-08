// Tracker sighting log (design/tracker-log.md): the decoder, a button's log read out over a direct link (saved as a
// file, with a summary), and live RSSI from the directly connected buttons.
"use strict";

const TRK = (() => {
  const SECTOR = 4096, FL_RUN = 0x10, FL_NETJUMP = 0x20, FL_COMPANY = 0x40, FL_NAMES = 0x80, FL2_RENUM = 0x01;
  const COMPANIES = { 0x004C: "Apple", 0x0006: "Microsoft", 0x0075: "Samsung", 0x00E0: "Google", 0x0157: "Huami",
    0x038F: "Xiaomi", 0x0059: "Nordic", 0x02E5: "Espressif", 0x0087: "Garmin", 0x009E: "Bose", 0x012D: "Sony" };
  class End extends Error {}       // ran out of what's there (a sector still being written, or read short)
  class Reserved extends Error {}  // a value that's never written: cut short, or damaged

  class Bits {
    constructor(b, avail, pos) { this.b = b; this.avail = avail * 8; this.pos = pos * 8; }
    read(n) {
      if (this.pos + n > this.avail) throw new End();
      let v = 0;
      for (let i = 0; i < n; i++, this.pos++) v = v * 2 + ((this.b[this.pos >> 3] >> (7 - (this.pos & 7))) & 1);
      return v;
    }
    pad() { this.pos = (this.pos + 7) & ~7; }
    restOnes() {  // everything from here to the end is erased flash
      for (let p = this.pos; p < this.avail; p++) if (!((this.b[p >> 3] >> (7 - (p & 7))) & 1)) return false;
      return true;
    }
  }

  function header(b, avail) {
    if (avail < 24) return null;
    const dv = new DataView(b.buffer, b.byteOffset, b.byteLength);
    const seq = dv.getUint32(0, true);
    if (seq === 0xFFFFFFFF || seq === 0) return null;
    const rate = dv.getInt8(18), n = dv.getUint16(22, true);
    if (avail < 26 + 2 * n || rate === 0) return null;
    const set = [];
    for (let i = 0; i < n; i++) set.push(dv.getUint16(24 + 2 * i, true));
    const f = dv.getUint8(19);
    return {
      seq, fracOff: dv.getUint16(4, true), local: dv.getUint32(6, true), off: Number(dv.getBigInt64(10, true)),
      frameMs: rate > 0 ? 1000 / rate : -rate * 1000, p: f & 15, run: !!(f & FL_RUN), netJump: !!(f & FL_NETJUMP),
      company: !!(f & FL_COMPANY), names: !!(f & FL_NAMES), renumbered: !!(dv.getUint8(20) & FL2_RENUM),
      lookback: dv.getUint8(21), set, relist: dv.getUint16(24 + 2 * n, true), relistAt: 26 + 2 * n,
    };
  }

  function readDef(r, h) {
    const a = [];
    for (let i = 0; i < 6; i++) a.push(r.read(8));
    if (a.every(x => x === 255)) throw new Reserved("all-ones address");
    const d = { addr: a.slice().reverse().map(x => x.toString(16).padStart(2, "0")).join(":").toUpperCase() };
    d.random = r.read(1) === 1;
    d.rotating = d.random && (a[5] >> 6) !== 3;
    const p = r.read(4);
    d.props = { connectable: !!(p & 8), scannable: !!(p & 4), directed: !!(p & 2), legacy: !!(p & 1) };
    if (h.company) d.company = r.read(16);
    if (h.names) {
      const n = r.read(4);
      let s = "";
      for (let i = 0; i < n; i++) s += String.fromCharCode(r.read(8));
      d.name = s;
    }
    return d;
  }

  // sectors: [{bytes: Uint8Array(4096), avail}], any order. Returns the frames in order, the definitions met, runs,
  // and the problems found. Each frame: {run, seq, local, t (network ms at its start), ms, heard: [{key, idx,
  // rssi, multi}], frac}. key: the address where its definition was found, else "run.idx".
  function decode(sectors, { dropLast = true } = {}) {
    const hs = [];
    for (const s of sectors) { const h = header(s.bytes, s.avail); if (h) hs.push({ h, s }); }
    hs.sort((a, b) => a.h.seq - b.h.seq);
    const out = { frames: [], defs: new Map(), runs: [], errors: [], sectors: hs.length, first: hs.length ? hs[0].h.seq : 0,
      last: hs.length ? hs[hs.length - 1].h.seq : 0, expected: 0, maxSet: 0, maxEntries: 0, relisted: 0, unknown: new Set() };
    let defs = new Map(), run = null;
    for (let k = 0; k < hs.length; k++) {
      const { h, s } = hs[k], next = hs[k + 1] && hs[k + 1].h;
      const contiguous = run && run.lastSeq === h.seq - 1 && !h.run;
      if (h.run || !contiguous) {
        run = { n: out.runs.length + 1, firstSeq: h.seq, start: h.local + h.off, frames: 0, startedMid: !h.run };
        out.runs.push(run);
        defs = new Map();
      } else if (h.renumbered) defs = new Map();
      run.lastSeq = h.seq;
      const r = new Bits(s.bytes, s.avail, h.relistAt);
      let set = h.set.slice(), inSet = new Set(set), fnum = 0;
      const known = idx => idx < 256 || defs.has(idx);
      const key = idx => (defs.get(idx) || {}).addr || `${run.n}.${idx}`;
      const nframes = next && next.seq === h.seq + 1 && !next.run && !next.renumbered ?
        Math.round(((next.local - h.local) >>> 0) / h.frameMs) : Infinity;
      if (nframes !== Infinity) out.expected += nframes;
      const before = out.frames.length;
      try {
        for (let i = 0; i < h.relist; i++) {
          const idx = r.read(16);
          if (idx === 0xFFFF) throw new Reserved("index 0xFFFF");
          const d = readDef(r, h);
          defs.set(idx, d);
          out.defs.set(d.addr, d);
          out.relisted++;
        }
        r.pad();
        while (fnum < nframes) {
          if (nframes === Infinity && r.restOnes()) break;
          const start = r.pos;
          try {
            const heard = set.map(() => r.read(1) === 0);
            const adds = [], f = { run: run.n, seq: h.seq, ms: h.frameMs, heard: [], frac: null };
            if (r.read(1) === 0) {
              const n = r.read(4) + 1;
              out.maxEntries = Math.max(out.maxEntries, n);
              for (let e = 0; e < n; e++) {
                const idx = r.read(16);
                if (idx === 0xFFFF) throw new Reserved("index 0xFFFF");
                if (r.read(1)) { const d = readDef(r, h); defs.set(idx, d); out.defs.set(d.addr, d); }
                if (!inSet.has(idx)) {
                  const v = r.read(8);
                  if ((v & 127) === 127 || !(v & 127)) throw new Reserved(`sighting ${v} on an add`);
                  adds.push(idx);
                  f.heard.push({ idx, rssi: -(v & 127), multi: !!(v & 128) });
                }
              }
            }
            const gone = new Set();
            set.forEach((idx, i) => {
              if (!heard[i]) return;
              const v = r.read(8);
              if (!v) gone.add(idx);
              else if ((v & 127) === 127) throw new Reserved("sighting 127");
              else f.heard.push({ idx, rssi: -(v & 127), multi: !!(v & 128) });
            });
            fnum++;
            if (h.p !== 15 && h.fracOff !== 0xFFFF && (fnum === h.fracOff || (fnum > h.fracOff && (fnum - h.fracOff) % (1 << h.p) === 0))) {
              const v = r.read(7);
              if (v === 127) throw new End();  // (not written)
              if (v > 100) throw new Reserved(`scan fraction ${v}`);
              f.frac = v;
              r.pad();
            }
            if (gone.size) set = set.filter(x => !gone.has(x));
            set.push(...adds);
            inSet = new Set(set);
            out.maxSet = Math.max(out.maxSet, set.length);
            f.local = h.local + (fnum - 1) * h.frameMs;
            f.t = f.local + h.off;
            for (const x of f.heard) { if (!known(x.idx)) out.unknown.add(`${run.n}.${x.idx}`); x.key = key(x.idx); }
            out.frames.push(f);
            run.frames++;
            run.end = f.t + h.frameMs;
          } catch (e) { r.pos = start; throw e; }
        }
      } catch (e) {
        if (e instanceof Reserved) out.errors.push(`sector ${h.seq}, frame ${fnum + 1}: ${e.message}`);
        else if (!(e instanceof End)) throw e;
      }
      if (nframes !== Infinity && fnum < nframes && !(s.avail < SECTOR))
        out.errors.push(`sector ${h.seq}: ${fnum} frames read of ${nframes}`);
      if (h.netJump) out.errors.push(`sector ${h.seq}: started after a network time jump of over 5 min (not an error)`);
      // The last frame of a run that ended (a later run follows): its last bits may have been cut by a reboot.
      if (dropLast && nframes === Infinity && next && out.frames.length > before) { out.frames.pop(); run.frames--; }
    }
    return out;
  }

  // ---- summary --------------------------------------------------------------------

  const hms = ms => { const s = Math.round(ms / 1000); return `${Math.floor(s / 3600)}h${String(Math.floor(s / 60) % 60).padStart(2, "0")}m${String(s % 60).padStart(2, "0")}s`; };
  const company = c => c === undefined ? "" : c === 0xFFFF ? "-" : COMPANIES[c] || `0x${c.toString(16).padStart(4, "0")}`;

  function summary(d) {
    const L = [];
    L.push(`${d.sectors} sectors (${d.first}..${d.last}), ${d.runs.length} run(s), ${d.frames.length} frames`
      + (d.expected ? ` (sectors with a known end: ${d.expected} expected)` : ""));
    for (const r of d.runs) L.push(`  run ${r.n}: ${r.frames} frames, ${hms((r.end || r.start) - r.start)}${r.startedMid ? " (its start not in this log)" : ""}`);
    const defs = [...d.defs.values()];
    const c = f => defs.filter(f).length;
    L.push(`nodes defined: ${defs.length} (public ${c(x => !x.random)}, random static ${c(x => x.random && !x.rotating)}, rotating ${c(x => x.rotating)})`
      + (d.unknown.size ? `; ${d.unknown.size} heard with no definition in this log` : "") + (d.relisted ? `; ${d.relisted} re-listed in headers` : ""));
    const byCo = new Map();
    for (const x of defs) byCo.set(company(x.company), (byCo.get(company(x.company)) || 0) + 1);
    if (byCo.size) L.push("  by company: " + [...byCo].sort((a, b) => b[1] - a[1]).slice(0, 10).map(([k, v]) => `${k || "?"} ${v}`).join(", "));
    const hn = d.frames.map(f => f.heard.length);
    if (hn.length) L.push(`heard per frame: mean ${(hn.reduce((a, b) => a + b, 0) / hn.length).toFixed(1)}, max ${Math.max(...hn)}; set up to ${d.maxSet}; entries in a frame up to ${d.maxEntries}`);
    const fr = d.frames.filter(f => f.frac !== null).map(f => f.frac);
    if (fr.length) L.push(`scan fractions (${fr.length}): min ${Math.min(...fr)} %, mean ${Math.round(fr.reduce((a, b) => a + b, 0) / fr.length)} %, max ${Math.max(...fr)} %`);
    const per = new Map();
    for (const f of d.frames) for (const x of f.heard) {
      const p = per.get(x.key) || { n: 0, best: -200, sum: 0 };
      p.n++; p.sum += x.rssi; p.best = Math.max(p.best, x.rssi);
      per.set(x.key, p);
    }
    L.push("most heard (frames, mean and best dBm):");
    for (const [k, p] of [...per].sort((a, b) => b[1].n - a[1].n).slice(0, 20)) {
      const x = d.defs.get(k);
      L.push(`  ${k.padEnd(17)} ${String(p.n).padStart(6)}  ${Math.round(p.sum / p.n)} / ${p.best}`
        + (x ? `  ${x.random ? x.rotating ? "rotating" : "static" : "public"}${x.props.connectable ? ", connectable" : ""}${x.company !== undefined ? ", " + company(x.company) : ""}${x.name ? ` "${x.name}"` : ""}` : ""));
    }
    if (d.errors.length) L.push("problems:", ...d.errors.slice(0, 30).map(e => "  " + e));
    return L.join("\n");
  }

  // ---- reading out (characteristic 11) ----------------------------------------------

  // A link's readout: op 1 (to the end, then stop) or 2 (then keep streaming). onData(session) on every piece.
  async function request(link, op, onData) {
    if (!link || !link.up || !link.svc) throw new Error("needs a button directly connected");
    const chr = await link.svc.getCharacteristic(CHR_TRACK).catch(() => null);
    if (!chr) throw new Error("firmware too old (no tracker log)");
    const sess = { link, op, sectors: new Map(), ended: false, bytes: 0, onData };
    link.trk = sess;
    if (link.trkChr !== chr) {
      chr.addEventListener("characteristicvaluechanged", e => {
        const s = link.trk, v = e.target.value;
        if (!s || v.byteLength < 4) return;
        const seq = v.getUint32(0, true);
        if (seq === 0xFFFFFFFF) s.ended = true;
        else if (v.byteLength >= 6) {
          const off = v.getUint16(4, true), data = new Uint8Array(v.buffer, v.byteOffset + 6, v.byteLength - 6);
          let x = s.sectors.get(seq);
          if (!x) s.sectors.set(seq, x = { bytes: new Uint8Array(SECTOR).fill(0xFF), avail: 0 });
          x.bytes.set(data.subarray(0, Math.max(0, SECTOR - off)), off);
          x.avail = Math.max(x.avail, Math.min(SECTOR, off + data.length));
          s.bytes += data.length;
          if (op === 2) for (const q of s.sectors.keys()) if (q < seq - 20) s.sectors.delete(q);  // (live: the recent ones)
        }
        if (s.onData) s.onData(s);
      });
      await chr.startNotifications();
      link.trkChr = chr;
    }
    const cmd = new Uint8Array(5);
    cmd[0] = op;  // from sequence 0: op 1, everything; op 2, the lookback window
    const p = link.queue.then(() => chr.writeValueWithResponse(cmd));
    link.queue = p.catch(() => {});
    await p;
    return sess;
  }
  async function stop(link) {
    if (!link || !link.trkChr) return;
    link.trk = null;
    const p = link.queue.then(() => link.trkChr.writeValueWithResponse(new Uint8Array([0])));
    link.queue = p.catch(() => {});
    await p.catch(() => {});
  }
  const fileBytes = sess => {
    const seqs = [...sess.sectors.keys()].sort((a, b) => a - b), out = new Uint8Array(seqs.length * SECTOR);
    seqs.forEach((q, i) => out.set(sess.sectors.get(q).bytes, i * SECTOR));
    return out;
  };
  const fromFile = buf => {
    const b = new Uint8Array(buf), s = [];
    for (let i = 0; i + SECTOR <= b.length; i += SECTOR) s.push({ bytes: b.subarray(i, i + SECTOR), avail: SECTOR });
    return s;
  };

  return { SECTOR, decode, summary, request, stop, fileBytes, fromFile, company };
})();

// A button's log: read out, saved as a file, summarised in its card (where the wake log goes).
async function trkDownload(card) {
  const st = $(card.el, ".wstat"), pre = $(card.el, ".wlog"), l = card.link();
  if (!l || !l.up) { st.textContent = "needs a direct link to this button"; return; }
  try {
    st.textContent = "asking…";
    const sess = await new Promise((resolve, reject) => {
      let last = 0;
      TRK.request(l, 1, s => {
        if (s.ended) resolve(s);
        else if (performance.now() - last > 300) { last = performance.now(); st.textContent = `reading… ${Math.round(s.bytes / 1024)} KB`; }
      }).catch(reject);
    });
    l.trk = null;
    const bytes = TRK.fileBytes(sess);
    const a = document.createElement("a");
    a.href = URL.createObjectURL(new Blob([bytes], { type: "application/octet-stream" }));
    a.download = `trackers-${card.label().replace(/[^\w-]+/g, "_")}-${new Date().toISOString().slice(0, 19).replace(/[:T]/g, "-")}.bin`;
    a.click();
    setTimeout(() => URL.revokeObjectURL(a.href), 10000);
    pre.textContent = `Tracker log, ${Math.round(bytes.length / 1024)} KB, saved as ${a.download}\n` + TRK.summary(TRK.decode(TRK.fromFile(bytes)));
    pre.hidden = false;
    $(card.el, ".wlog-hide").hidden = $(card.el, ".wlog-copy").hidden = false;
    st.textContent = "";
  } catch (err) { st.textContent = err.message; }
}

// ---- the Trackers section: live RSSI, and opening a saved log ------------------------

const trkLive = {
  on: false, timer: null, windowMs: 5 * 60 * 1000,
  colours: ["#1f77b4", "#d62728", "#2ca02c", "#9467bd", "#ff7f0e", "#17becf", "#8c564b", "#e377c2"],
  async toggle() {
    const st = document.getElementById("trk-st"), btn = document.getElementById("trk-live");
    if (this.on) {
      this.on = false;
      clearInterval(this.timer);
      for (const l of net.links) if (l.trk && l.trk.op === 2) await TRK.stop(l);
      btn.textContent = "Live RSSI";
      st.textContent = "stopped";
      return;
    }
    const links = [...net.links].filter(l => l.up);
    if (!links.length) { st.textContent = "needs a button directly connected"; return; }
    this.on = true;
    btn.textContent = "Stop";
    const errs = [];
    for (const l of links) await TRK.request(l, 2).catch(e => errs.push(`${l.label()}: ${e.message}`));
    st.textContent = errs.join("; ");
    this.timer = setInterval(() => this.draw(), 1000);
  },
  draw() {
    const box = document.getElementById("trk-charts");
    // Per button: its frames, by node (address where known): [t, dBm] points.
    const series = new Map(), names = new Map();
    let latest = 0, buttonsN = 0;
    for (const l of net.links) {
      const s = l.trk;
      if (!s || s.op !== 2) continue;
      const d = TRK.decode([...s.sectors.values()], { dropLast: false });
      const b = l.label(), colour = this.colours[buttonsN++ % this.colours.length];
      names.set(b, colour);
      for (const f of d.frames) {
        latest = Math.max(latest, f.t + f.ms);
        for (const x of f.heard) {
          if (!series.has(x.key)) series.set(x.key, { def: d.defs.get(x.key), by: new Map() });
          const n = series.get(x.key);
          if (!n.by.has(b)) n.by.set(b, []);
          n.by.get(b).push([f.t + f.ms / 2, x.rssi]);
        }
      }
    }
    const from = latest - this.windowMs;
    const rows = [...series].map(([k, n]) => {
      let best = -200, last = 0;
      for (const pts of n.by.values()) for (const [t, v] of pts) if (t >= from) { best = Math.max(best, v); last = Math.max(last, t); }
      return { k, n, best, last };
    }).filter(r => r.last).sort((a, b) => b.best - a.best).slice(0, 16);
    document.getElementById("trk-key").innerHTML = [...names].map(([b, c]) => `<span style="color:${c}">■ ${escHtml(b)}</span>`).join(" ");
    const W = 600, H = 70, y = v => H - 4 - (Math.max(-100, Math.min(-30, v)) + 100) / 70 * (H - 8), x = t => (t - from) / this.windowMs * W;
    box.innerHTML = rows.map(({ k, n, best }) => {
      const lines = [...n.by].map(([b, pts]) => {
        // gaps where it wasn't heard: a new line after more than 5 s
        let dpath = "", prev = -Infinity;
        for (const [t, v] of pts) if (t >= from) { dpath += `${t - prev > 5000 ? "M" : "L"}${x(t).toFixed(1)},${y(v).toFixed(1)}`; prev = t; }
        return `<path d="${dpath}" fill="none" stroke="${names.get(b)}" stroke-width="1.5"/>`;
      }).join("");
      const def = n.def, label = `${k}${def ? ` · ${def.random ? def.rotating ? "rotating" : "static" : "public"}${def.company !== undefined ? " · " + TRK.company(def.company) : ""}${def.name ? ` · "${def.name}"` : ""}` : ""} · best ${best} dBm`;
      return `<div class="trk-chart"><div class="note">${escHtml(label)}</div><svg viewBox="0 0 ${W} ${H}" preserveAspectRatio="none">`
        + [-40, -60, -80, -100].map(v => `<line x1="0" x2="${W}" y1="${y(v)}" y2="${y(v)}" class="trk-grid"/><text x="2" y="${y(v) - 1}" class="trk-ax">${v}</text>`).join("")
        + lines + `</svg></div>`;
    }).join("") || `<p class="note">Nothing heard yet.</p>`;
  },
};

document.getElementById("trk-live").addEventListener("click", () => trkLive.toggle());
document.getElementById("trk-open").addEventListener("click", () => document.getElementById("trk-file").click());
document.getElementById("trk-file").addEventListener("change", async ev => {
  const f = ev.target.files[0], pre = document.getElementById("trk-sum");
  if (!f) return;
  try { pre.textContent = `${f.name}\n` + TRK.summary(TRK.decode(TRK.fromFile(await f.arrayBuffer()))); }
  catch (err) { pre.textContent = `${f.name}: ${err.message}`; }
  pre.hidden = false;
});

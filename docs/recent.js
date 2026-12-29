// Saves the recent part of the control page's recording (slog.js, rec), which can be too big to send whole.
// The file is a page recording ("PAGEREC1", then per frame f64 wall-clock ms, u16 node, u16 length, the frame), and at its
// end a JSON of what else is needed to work from it, in frames of type 255 (skipped by the replay):
// u8 1, u8 255, u16 part, u16 parts, then up to 60000 bytes of it.
"use strict";
const el = id => document.getElementById(id);
const SETTINGS = 13, PLACE = 19;  // event types (index.html, EV)
let got = null, run = 0;  // {chunks, bytes, from, to, whole}; the latest look (an older one still going is dropped)

const openDb = (name, make) => new Promise((ok, no) => {
  const r = indexedDB.open(name, 1);
  r.onupgradeneeded = () => make(r.result);  // (as index.html and slog.js make them, if they haven't yet)
  r.onsuccess = () => ok(r.result);
  r.onerror = () => no(r.error);
});
const say = (t, cls) => { el("msg").textContent = t; el("msg").className = "msg " + (cls || ""); };
const mb = n => `${(n / 1048576).toFixed(1)} MB`;

// The recording is in chunks of about 5 s, in order: read from the newest back, stopping at the first that starts
// before the time wanted (then cut to it, frame by frame).
async function look() {
  const me = ++run, since = Date.now() - +el("span").value * 3600e3;
  got = null;
  el("save").disabled = true;
  say("Looking…");
  try {
    const db = await openDb("pagerec", d => d.createObjectStore("chunks", { autoIncrement: true }));
    const chunks = [];
    let bytes = 0, from = null, to = null;
    await new Promise((ok, no) => {
      const r = db.transaction("chunks").objectStore("chunks").openCursor(null, "prev");
      r.onerror = () => no(r.error);
      r.onsuccess = () => {
        const c = r.result;
        if (!c || me !== run) return ok();
        const u = c.value, v = new DataView(u.buffer, u.byteOffset, u.byteLength);
        let p = 0, keep = -1, last = 0;
        while (p + 12 <= u.length) {
          const t = v.getFloat64(p, true);
          if (t >= since) { if (keep < 0) { keep = p; from = t; } last = t; }
          p += 12 + v.getUint16(p + 10, true);
        }
        if (keep >= 0) {
          const part = keep ? u.slice(keep) : u;
          chunks.push(part);
          bytes += part.length;
          if (to === null) to = last;
        }
        if (keep !== 0) return ok();  // (this one starts before it, or is all before it)
        if (chunks.length % 500 === 0) say(`Looking… ${mb(bytes)}`);
        c.continue();
      };
    });
    db.close();
    if (me !== run) return;
    if (!chunks.length) return say("Nothing was recorded in that time, in this browser.", "warn");
    got = { chunks: chunks.reverse(), bytes };
    el("save").disabled = false;
    say(`${mb(bytes)} before compressing, from ${new Date(from).toLocaleString()} to ${new Date(to).toLocaleString()}.`);
  } catch (e) { if (me === run) say(`Couldn't read the recording: ${e.message}`, "bad"); }
}

// What else a reader needs: the timeline's events of that time and every node's latest settings and place (they can be
// older), this browser's map settings, and which version of the page is in its cache.
async function extras() {
  const st = { saved: Date.now(), hours: +el("span").value, map: {}, caches: [], events: {} };
  for (const k of ["locateSet", "trackerLevels", "mapOffset"]) try { st.map[k] = JSON.parse(localStorage.getItem(k)); } catch {}
  try { st.caches = await caches.keys(); } catch {}
  try {
    const db = await openDb("timeline", d => d.createObjectStore("ev"));
    const all = await new Promise((ok, no) => {
      const out = [], r = db.transaction("ev").objectStore("ev").openCursor();
      r.onerror = () => no(r.error);
      r.onsuccess = () => { const c = r.result; if (!c) return ok(out); out.push([c.key, c.value]); c.continue(); };
    });
    db.close();
    let end = 0;
    for (const [, l] of all) if (l.length) end = Math.max(end, l[l.length - 1][0]);
    const hex = d => Array.from(d, x => x.toString(16).padStart(2, "0")).join("");
    for (const [o, l] of all) {
      const last = new Map();
      l.forEach((e, i) => { if (e[1] === SETTINGS || e[1] === PLACE) last.set(e[1], i); });
      const keep = new Set(last.values());
      st.events[o] = l.filter((e, i) => e[0] >= end - st.hours * 3600e3 || keep.has(i)).map(([t, type, d]) => [t, type, hex(d)]);
    }
  } catch (e) { st.eventsError = e.message; }
  const b = new TextEncoder().encode(JSON.stringify(st)), N = 60000, parts = Math.ceil(b.length / N), out = [];
  for (let k = 0; k < parts; k++) {
    const body = b.subarray(k * N, (k + 1) * N), f = new Uint8Array(12 + 6 + body.length), v = new DataView(f.buffer);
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

async function save() {
  if (!got) return;
  const g = got;
  el("save").disabled = true;
  say("Making the file…");
  try {
    let blob = new Blob([new TextEncoder().encode("PAGEREC1"), ...g.chunks, ...await extras()]);
    const gz = el("gz").checked && typeof CompressionStream !== "undefined";
    if (gz) blob = await new Response(blob.stream().pipeThrough(new CompressionStream("gzip"))).blob();
    const a = document.createElement("a"), d = new Date(Date.now() - new Date().getTimezoneOffset() * 60e3);
    a.href = URL.createObjectURL(blob);
    a.download = `recent-recording-${d.toISOString().slice(0, 16).replace(/[:T]/g, "")}.bin${gz ? ".gz" : ""}`;
    a.click();
    setTimeout(() => URL.revokeObjectURL(a.href), 60000);
    say(`Saved ${a.download}: ${mb(blob.size)}.`, "ok");
  } catch (e) { say(`Couldn't make the file: ${e.message}`, "bad"); }
  el("save").disabled = false;
}

el("span").addEventListener("change", look);
el("save").addEventListener("click", save);
look();

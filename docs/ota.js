// Firmware update over a direct link (design/ota.md, src/ota.c): pick a firmware.bin (from `pio run -e button`,
// .pio/build/button/firmware.bin), send it, and the button restarts into it on trial. When this page reconnects
// and finds that image running, it keeps it; a restart before then goes back to the old one.
"use strict";
const CHR_OTA = uuid("b");

const ota = (() => {
  const OP = { BEGIN: 1, DATA: 2, END: 3, ABORT: 4, KEEP: 5, STATUS: 6 };
  const S = { RECEIVING: 2, DONE: 4, FAILED: 5 };
  const ERR = ["", "another update is going to it", "too large for an app slot", "not this firmware's image",
    "a flash write failed", "the image didn't check out (corrupt or cut short)", "stopped", "", "the firmware running now is on trial: keep it (or restart the button) first",
    "no data for 30 s", "ended before all of it came"];
  const RESEND = 7;
  const WINDOW = 8192;   // bytes sent past what the button has written (it has 16 KB of room)
  const KEY = "otaSent";  // localStorage: device id -> the firmware line the image will show, until kept
  const jobs = new Map(); // Btn -> {stop}
  const notes = new Map(); // device id -> the latest line for that button's Firmware row

  const sentMap = () => { try { return JSON.parse(localStorage.getItem(KEY) || "{}"); } catch { return {}; } };
  const setSent = (id, fw0) => {
    const m = sentMap();
    if (fw0) m[id] = fw0; else delete m[id];
    try { localStorage.setItem(KEY, JSON.stringify(m)); } catch {}
  };
  const parse = dv => ({ state: dv.getUint8(0), err: dv.getUint8(1), trial: dv.getUint8(2), mtu: dv.getUint16(4, true),
    size: dv.getUint32(6, true), next: dv.getUint32(10, true), written: dv.getUint32(14, true) });
  const errText = s => ERR[s.err] || `error ${s.err}`;

  function note(b, link, t) {
    if (link) notes.set(link.device.id, t);
    const el = b && b.el.querySelector(".ota-st");
    if (el) el.textContent = t;
  }

  // What the image is: an app image for the C6 with an app description (esp_app_desc_t, after the 24-byte image header
  // and the first 8-byte segment header). The firmware line it will show is worked out as src/ble.c makes it.
  function describe(buf) {
    const dv = new DataView(buf);
    if (buf.byteLength < 32 + 256 || dv.getUint8(0) !== 0xE9) throw new Error("not an app image: pick firmware.bin from .pio/build/button");
    if (dv.getUint16(12, true) !== 0x000D) throw new Error("not built for the ESP32-C6");
    if (dv.getUint32(32, true) !== 0xABCD5432) throw new Error("no app description in it (a bootloader or merged image?): pick firmware.bin");
    const str = (o, n) => new TextDecoder().decode(new Uint8Array(buf, o, n)).replace(/\0[\s\S]*$/, "");
    const elf = [...new Uint8Array(buf, 176, 5)].map(x => x.toString(16).padStart(2, "0")).join("");
    const version = str(48, 32);
    return { version, project: str(80, 32), time: str(112, 16), date: str(128, 16), fw0: `git:${version} elf:${elf}` };
  }

  function pick(b) {
    const l = b.link();
    if (!l || !l.up) return alert("A firmware update needs a direct connection to this button.");
    if (jobs.has(b)) return;
    const inp = b.el.querySelector(".ota-file");
    inp.value = "";
    inp.onchange = async () => {
      const f = inp.files[0];
      if (!f) return;
      let buf, d;
      try { buf = await f.arrayBuffer(); d = describe(buf); }
      catch (e) { return note(b, l, e.message); }
      const cur = l.fw ? l.fw[0] : "(not read)";
      if (!confirm(`Update ${b.label()}?\n\nNow: ${cur}\nNew: ${d.fw0}, built ${d.date} ${d.time} (${(buf.byteLength / 1024).toFixed(0)} KB)\n\n` +
        "It restarts into the new firmware on trial; this page keeps it when it reconnects. A restart before that goes back to the old one.")) return;
      send(b, l, buf, d).catch(e => note(b, l, `update failed: ${e.message}`));
    };
    inp.click();
  }

  async function send(b, l, buf, d) {
    const job = { stop: false };
    jobs.set(b, job);
    b.el.querySelector(".ota-stop").hidden = false;
    let chr = null, on = null;
    try {
      chr = await l.op(() => l.svc.getCharacteristic(CHR_OTA)).catch(() => null);
      if (!chr) throw new Error("this button's firmware has no update over Bluetooth: flash it over USB once");
      let st = null, wake = null;
      on = e => { st = parse(e.target.value); if (wake) wake(); };
      chr.addEventListener("characteristicvaluechanged", on);
      const wait = ms => new Promise((res, rej) => {
        const t = setTimeout(() => { wake = null; rej(new Error("no answer from the button")); }, ms);
        wake = () => { clearTimeout(t); wake = null; res(); };
      });
      const refused = async () => {
        const s = await l.op(() => chr.readValue()).then(parse).catch(() => null);
        return new Error(s ? errText(s) : "refused");
      };
      await l.op(() => chr.startNotifications());
      note(b, l, "starting…");
      const begin = new Uint8Array(5);
      begin[0] = OP.BEGIN;
      new DataView(begin.buffer).setUint32(1, buf.byteLength, true);
      try { await l.op(() => chr.writeValueWithResponse(begin)); } catch { throw await refused(); }
      while (!st || st.state !== S.RECEIVING) {
        if (st && st.state === S.FAILED) throw new Error(errText(st));
        await wait(10000);
      }
      // Chunks: the command byte and the offset, then as much as fits the link's ATT MTU.
      const chunk = Math.max(16, Math.min(st.mtu, 247) - 3 - 5), size = buf.byteLength, t0 = performance.now();
      let sent = 0, shown = 0;
      while (st.written < size) {
        if (job.stop) {
          await l.op(() => chr.writeValueWithResponse(new Uint8Array([OP.ABORT]))).catch(() => {});
          throw new Error("stopped");
        }
        if (!l.device.gatt.connected) throw new Error("the link dropped");
        if (st.state === S.FAILED) throw new Error(errText(st));
        if (st.err === RESEND && st.next < sent) { sent = st.next; st.err = 0; }  // (a chunk was dropped: from there)
        if (sent < size && sent - st.written < WINDOW) {
          const n = Math.min(chunk, size - sent), c = new Uint8Array(5 + n);
          c[0] = OP.DATA;
          new DataView(c.buffer).setUint32(1, sent, true);
          c.set(new Uint8Array(buf, sent, n), 5);
          try { await l.op(() => chr.writeValueWithoutResponse(c)); sent += n; }
          catch (e) { if (!l.device.gatt.connected) throw e; await new Promise(r => setTimeout(r, 200)); }
        } else {
          await wait(15000);
        }
        const now = performance.now();
        if (now - shown > 500) {
          shown = now;
          const kb = st.written / 1024, secs = (now - t0) / 1000;
          note(b, l, `${Math.floor(100 * st.written / size)}% · ${kb.toFixed(0)} of ${(size / 1024).toFixed(0)} KB · ${(kb / secs).toFixed(1)} KB/s`);
        }
      }
      note(b, l, "checking…");
      try { await l.op(() => chr.writeValueWithResponse(new Uint8Array([OP.END]))); } catch { throw await refused(); }
      while (st.state !== S.DONE) {
        if (st.state === S.FAILED) throw new Error(errText(st));
        await wait(20000);
      }
      setSent(l.device.id, d.fw0);
      const secs = ((performance.now() - t0) / 1000).toFixed(0);
      note(b, l, `sent in ${secs} s and checked: restarting into it (kept when this page reconnects)`);
    } finally {
      if (chr && on) chr.removeEventListener("characteristicvaluechanged", on);
      jobs.delete(b);
      b.el.querySelector(".ota-stop").hidden = true;
    }
  }

  function stop(b) { const j = jobs.get(b); if (j) j.stop = true; }

  // On every connect, once the firmware line is read: an image this page sent, running on trial, is kept.
  async function connected(l) {
    const want = sentMap()[l.device.id];
    if (!want || !l.fw) return;
    const b = l.nodeId !== null ? buttons.get(l.nodeId) : null;
    if (l.fw[0] !== want) {
      setSent(l.device.id, null);
      return note(b, l, `the update didn't stay: it went back to ${l.fw[0]}`);
    }
    if (l.fw[3] !== "trial") {
      setSent(l.device.id, null);
      return note(b, l, "updated");
    }
    if (await keep(l)) note(b, l, "updated, and kept");
  }

  async function keep(l) {
    try {
      const chr = await l.op(() => l.svc.getCharacteristic(CHR_OTA));
      await l.op(() => chr.writeValueWithResponse(new Uint8Array([OP.KEEP])));
      setSent(l.device.id, null);
      l.fw[3] = "kept";
      return true;
    } catch (e) {
      notes.set(l.device.id, `couldn't keep it: ${e.message}`);
      return false;
    }
  }

  // The Firmware row, from render: what's going on, the Keep button for an image on trial, Update while linked.
  function render(b, l) {
    const e = b.el, busy = jobs.has(b);
    e.querySelector('[data-op="otapick"]').disabled = !l || !l.up || busy;
    e.querySelector(".ota-keep").hidden = !(l && l.up && l.fw && l.fw[3] === "trial") || busy;
    if (!busy) e.querySelector(".ota-st").textContent = (l && notes.get(l.device.id)) || "";
  }

  return { pick, stop, connected, keep: b => { const l = b.link(); if (l && l.up) keep(l).then(() => b.render()); }, render };
})();

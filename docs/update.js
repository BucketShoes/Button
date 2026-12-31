// Firmware update over BLE (design/update.md in the repository). A node's app is asked to restart into its update loader,
// a small firmware of its own (loader/); the loader is given the image and starts it. Each node added goes through the
// steps (STEPS) by itself, side by side with the others, or a step at a time by its Next button. The loader has the
// app's Bluetooth address, so the device chosen once is good for all of it; one from before 2026-12-30 has another, and
// has to be chosen too. With ?demo, simulated nodes (at the end of this file).
"use strict";
const uuid = n => `5c0b00${n.toString(16).padStart(2, "0")}-7a1e-4d2b-9f3a-6b1e2d3c4f50`;
const APP = { svc: uuid(1), cmd: uuid(4), fw: uuid(9) };
const LDR = { svc: uuid(0x20), info: uuid(0x21), ctl: uuid(0x22), data: uuid(0x23) };
const OP_LOADER = 29;                              // to the app (src/main.c)
const CTL = { BEGIN: 1, STOP: 2, START_APP: 3, READ: 4, WRITE: 5 };   // to the loader (loader/src/main.c)
const ST = { IDLE: 0, STARTING: 1, RECEIVING: 2, CHECKING: 3, DONE: 4, FAILED: 5 };
const ERR = {
  1: "This isn't firmware for these buttons.",
  2: "This firmware is for another chip.",
  3: "This firmware is for another board.",
  4: "The file is the wrong size for this board.",
  5: "The button couldn't write its flash.",
  6: "The image didn't pass its check once written.",
  7: "Stopped.",
  8: "The button waited 20 s for data and gave up.",
  9: "Its firmware was only just updated: it has to run for 10 s first.",
};
const WINDOW = 24 * 1024;  // bytes sent past what the loader has written (its buffer is 40 KB)
const APP_WINDOW = 4096;   // the same for the app writing its loader (src/update.c: it has no buffer but Bluetooth's own)
const STALL_MS = 2000;     // nothing taken for this long: ask where it is and go on from there
// Why the loader started (esp_reset_reason), where that says what ended an app's trial.
const RESET = { 1: "it lost power", 3: "it restarted itself", 4: "it crashed", 5: "it hung", 6: "it hung", 7: "it hung", 9: "its supply dipped (brown-out)", 11: "USB reset it" };
const FR = { DATA: 0x80, END: 0x81, BLANK: 0x82, PACKED: 0x83 };  // what a read sends back (loader/src/main.c)
const SCANLOG = 0x42, AUDIO = 0x40, TIMELINE = 0x41, NVS = 0x02, COREDUMP = 0x03, WDTDUMP = 0x43;  // partition subtypes
const FLASH = 0xF0, RTC = 0xF1;                    // and the loader's own: the whole flash, the RTC memory
const READ_AT_ONCE = 128 * 1024;  // asked for at a time
const NET = uuid(6);
const CONNECT_MS = 15000;    // a connect with no answer by then is given up, and tried again
const BACK_MS = 60000;       // a node that restarted, or whose link went: tried again for this long (the loader waits 3 min)
const CHIP_C6 = 13;

const $ = id => document.getElementById(id);
const demo = new URLSearchParams(location.search).has("demo");
const sleep = ms => new Promise(r => setTimeout(r, ms));
const text = dv => new TextDecoder().decode(dv);
const kb = n => `${Math.round(n / 1024)} KB`;

let bt = navigator.bluetooth;
let file = null;    // the firmware: { name, bytes, loader (it's one), board, version, built, at (built, ms) }
let ldrFile = null; // the update loader
let clip = null;    // the sound clip: { name, bytes, secs }
const nodes = [];   // Node, in the order they were added

function say(id, msg, cls = "") {
  const e = $(id);
  e.textContent = msg || "";
  e.className = `msg ${cls}`;
  e.hidden = !msg;
}

// ---- the file ----------------------------------------------------------------------
// The checks the loader makes too (check_head), so a wrong file is said before anything restarts.
function parseImage(name, buf) {
  const b = new Uint8Array(buf), dv = new DataView(buf);
  const str = (at, n) => text(b.subarray(at, at + n)).split("\0")[0];
  const DESC = 24 + 8, OURS = DESC + 256;
  if (b.length < 4096 || b[0] !== 0xE9 || dv.getUint32(DESC, true) !== 0xABCD5432) throw new Error("This isn't an ESP32 app image.");
  if (dv.getUint16(12, true) !== CHIP_C6) throw new Error("This firmware is for another chip.");
  const loader = str(OURS, 8) === "CAPTLDR";
  if (!loader && str(OURS, 8) !== "CAPTBTN") {
    throw new Error(str(DESC + 48, 32) === "button_loader" ? "This loader is from before the app could write one." : str(DESC + 48, 32) === "capture_button"
      ? "This build is from before updates over Bluetooth: it can't be written this way."
      : "This isn't firmware for these buttons. Pick a file from update-files/.");
  }
  const built = `${str(DESC + 96, 16)} ${str(DESC + 80, 16)}`;
  return { name, bytes: b, loader, board: str(OURS + 8, 24), version: str(DESC + 16, 32), built, at: Date.parse(built) };
}

// A sound clip (src/audio.h): "PCM1", u32 rate, u32 samples, u32 format (0: 16-bit, else ADPCM's bits), then the data.
function parseClip(name, buf) {
  const dv = new DataView(buf), n = dv.getUint32(8, true), fmt = dv.getUint32(12, true);
  if (dv.getUint32(4, true) !== 32000) throw new Error("This clip isn't at 32 kHz, the only rate the buttons play.");
  if (!n || fmt === 1 || fmt > 6 && fmt !== 16) throw new Error("This clip's format isn't one the buttons play.");
  if (buf.byteLength < 16 + n * (fmt && fmt !== 16 ? fmt : 16) / 8) throw new Error("This clip is cut short.");
  return { name, bytes: new Uint8Array(buf), secs: n / 32000 };
}
const isClip = buf => buf.byteLength > 16 && text(new DataView(buf, 0, 4)) === "PCM1";
// A packed block (src/lz.h: LZ4's block format): n bytes, or null when it doesn't come out right.
function unpack(p, n) {
  const out = new Uint8Array(n);
  let i = 0, o = 0;
  const len = v => { if (v === 15) { let x; do { x = p[i++]; v += x; } while (x === 255); } return v; };
  while (i < p.length) {
    const t = p[i++], lit = len(t >> 4);
    if (!(i + lit <= p.length && o + lit <= n)) return null;
    out.set(p.subarray(i, i + lit), o);
    i += lit; o += lit;
    if (i === p.length) break;
    const back = p[i] | p[i + 1] << 8;
    i += 2;
    let m = len(t & 15) + 4;
    if (!(back && back <= o && o + m <= n)) return null;
    for (; m > 0; m--, o++) out[o] = out[o - back];  // (one at a time: it may run into what it's making)
  }
  return o === n ? out : null;
}
const PACK_BLOCK = 16384;    // as the loader's
const CRC = Uint32Array.from({ length: 256 }, (_, c) => { for (let k = 0; k < 8; k++) c = c >>> 1 ^ (c & 1 ? 0xEDB88320 : 0); return c; });
const crc32 = b => {
  let c = ~0;
  for (let i = 0; i < b.length; i++) c = c >>> 8 ^ CRC[(c ^ b[i]) & 255];
  return ~c >>> 0;
};

$("file").addEventListener("change", async () => {
  file = ldrFile = clip = null;
  const bad = [];
  for (const f of $("file").files) {
    try {
      const buf = await f.arrayBuffer();
      if (isClip(buf)) { if (clip) throw new Error("One clip at a time."); clip = parseClip(f.name, buf); continue; }
      const i = parseImage(f.name, buf);
      if (i.loader ? ldrFile : file) throw new Error(`One ${i.loader ? "loader" : "firmware"} at a time.`);
      if (i.loader) ldrFile = i; else file = i;
    } catch (e) { bad.push(`${f.name}: ${e.message}`); }
  }
  if (file && ldrFile && file.board !== ldrFile.board) bad.push("These two are for different boards.");
  say("file-msg", bad.join(" "), "bad");
  for (const n of nodes) if (!n.running) n.fresh();
  render();
});
function showFile() {
  $("file-info").replaceChildren(...[["Firmware", file], ["Loader", ldrFile]].filter(x => x[1])
    .map(([k, f]) => [k, `${f.version} for ${f.board}, built ${f.built}, ${kb(f.bytes.length)}`])
    .concat(clip ? [["Sound clip", `${clip.name}, ${clip.secs.toFixed(1)} s, ${kb(clip.bytes.length)}`]] : [])
    .flatMap(kv => ["dt", "dd"].map((t, i) => { const e = document.createElement(t); e.textContent = kv[i]; return e; })));
  $("file-info").hidden = !file && !ldrFile && !clip;
}
const GET = ["slog", "tline", "crash", "rtc", "dump"];  // (steps too, in this order)
const wants = () => GET.filter(k => $("get").querySelector(`[value=${k}]`).checked);
const chosen = () => !!(file || ldrFile || clip || wants().length);
let picked = false;  // (what to download was ticked by hand: as it comes, it isn't enough to restart a node by itself, see add)
$("get").addEventListener("click", e => {
  const b = e.target.closest("[data-get]");
  if (!b) return;
  for (const k of GET) $("get").querySelector(`[value=${k}]`).checked = b.dataset.get.split(" ").includes(k);
  b.dispatchEvent(new Event("change", { bubbles: true }));
});
$("get").addEventListener("change", () => { picked = true; for (const n of nodes) if (!n.running) n.fresh(); render(); });

// ---- a node ------------------------------------------------------------------------

// What a node goes through: looked at, then its loader's steps if there's a loader to write (while its firmware runs, so
// before it restarts, or after if only the new firmware can), and its firmware's.
const STEPS = { look: "Connect", lwrite: "Write the update loader", lcheck: "Check the loader", restart: "Restart into the loader",
  loader: "Connect to the loader", slog: "Download the scan log", tline: "Download the timeline", crash: "Download the crash dumps", rtc: "Download the RTC memory", dump: "Download the raw image", clip: "Write the sound clip", leave: "Start its firmware again", write: "Write the firmware", check: "Check it", start: "Start the new firmware",
  confirm: "Connect and confirm the version" };
const LDR_STEPS = ["lwrite", "lcheck"], APP_STEPS = ["write", "check", "start", "confirm"];
const stamp = () => new Date().toISOString().slice(0, 16).replace(/[:T]/g, "");
// A zip of [name, bytes], compressed by the browser.
async function zip(files) {
  const out = [], dir = [], enc = new TextEncoder();
  let at = 0;
  for (const [name, u] of files) {
    const z = new Uint8Array(await new Response(new Blob([u]).stream().pipeThrough(new CompressionStream("deflate-raw"))).arrayBuffer());
    const n = enc.encode(name), h = new DataView(new ArrayBuffer(26));  // (what the local and central headers share)
    h.setUint16(0, 20, true); h.setUint16(4, 8, true); h.setUint16(8, 0x21, true); h.setUint32(10, crc32(u), true);
    h.setUint32(14, z.length, true); h.setUint32(18, u.length, true); h.setUint16(22, n.length, true);
    out.push(new Uint8Array([0x50, 0x4B, 3, 4]), new Uint8Array(h.buffer), n, z);
    const c = new DataView(new ArrayBuffer(16));
    c.setUint32(12, at, true);
    dir.push(new Uint8Array([0x50, 0x4B, 1, 2, 20, 0]), new Uint8Array(h.buffer), new Uint8Array(c.buffer).subarray(2), n);
    at += 30 + n.length + z.length;
  }
  const e = new DataView(new ArrayBuffer(22)), size = dir.reduce((a, b) => a + b.length, 0);
  e.setUint32(0, 0x06054B50, true); e.setUint16(8, files.length, true); e.setUint16(10, files.length, true);
  e.setUint32(12, size, true); e.setUint32(16, at, true);
  return new Blob([...out, ...dir, e.buffer]);
}
class Stopped extends Error {}
class NeedPick extends Error {}  // the loader has to be chosen by hand
class Older extends Error {}     // the file is older than what's running: only if it's really wanted

class Node {
  constructor(device) {
    this.device = device;     // the one chosen (the app's; with a loader that shares its address, the loader's too)
    this.ldr = null;          // the loader's own device, if it has another address
    this.id = null;
    this.name = device.name || "Node";
    this.link = null;         // { device, kind: "app" | "loader", ... } while connected
    this.steps = ["look"];    // (planned once it has been looked at)
    this.at = 0;              // the one that's next, or going
    this.older = false;       // waits for a yes to an older file
    this.sure = false;        // Stop was pressed: asks first
    this.running = this.stopping = false;
    this.msg = ""; this.cls = ""; this.part = 0;
    this.pick = false;        // waits for its loader to be chosen
    this.wake = null;
    this.gone = e => {
      if (!this.link || e.target !== this.link.device) return;
      this.link = null;
      if (this.wake) this.wake();
      render();
    };
    this.build();
  }

  // --- the link
  async open(device) {
    device.removeEventListener("gattserverdisconnected", this.gone);
    device.addEventListener("gattserverdisconnected", this.gone);
    let timer;
    const late = new Promise((_, no) => { timer = setTimeout(() => no(new Error("It doesn't answer.")), CONNECT_MS); });
    const p = this.look(device);
    p.catch(() => {});  // (lost if late won)
    try {
      this.link = await Promise.race([p, late]);
    } catch (e) {
      device.gatt.disconnect();
      throw e;
    } finally { clearTimeout(timer); }
    if (this.link.id) this.id = this.link.id;
    if (this.link.board) this.board = this.link.board;
    if (this.link.kind === "app") this.name = device.name || this.name;
    render();
    return this.link;
  }

  async look(device) {
    const server = await device.gatt.connect();
    const svc = await server.getPrimaryService(LDR.svc).catch(() => null);
    const info = svc && await svc.getCharacteristic(LDR.info), said = info ? text(await info.readValue()).split("\n") : [];
    const l = { device, kind: said.length && said[0] !== "app" ? "loader" : "app", info };  // (the app has the loader's service too, and says so)
    if (l.kind === "loader" || +said[1]) {
      l.ctl = await svc.getCharacteristic(LDR.ctl);
      l.data = await svc.getCharacteristic(LDR.data);
      l.ctl.addEventListener("characteristicvaluechanged", e => {
        if (e.target.value.getUint8(0) >= 0x80) { if (l.onFrame) l.onFrame(e.target.value); return; }
        l.status = parseStatus(e.target.value);
        if (this.wake) this.wake();
      });
      await l.ctl.startNotifications();
    }
    if (l.kind === "loader") { await readLoader(l); return l; }
    const app = l.app = await server.getPrimaryService(APP.svc);
    l.ldrRoom = +said[1] || 0;  // (it can write its loader: how large)
    l.cmd = await app.getCharacteristic(APP.cmd);
    l.fw = await app.getCharacteristic(APP.fw);
    await readApp(l);
    return l;
  }

  // Connects again and again until it's there, for up to ms.
  async back(device, what, ms = BACK_MS) {
    const until = Date.now() + ms;
    for (;;) {
      this.check();
      this.say(what);
      try { return await this.open(device); } catch (e) {
        if (Date.now() > until) throw e;
      }
      await sleep(1500);
    }
  }
  // Waits for the node to go, as it restarts.
  async leaves(ms) {
    for (const until = Date.now() + ms; this.link && Date.now() < until;) await sleep(100);
    return !this.link;
  }
  check() { if (this.stopping) throw new Stopped("Stopped."); }
  get now() { return this.steps[this.at]; }  // (undefined: all done)
  get done() { return this.at >= this.steps.length; }
  go(step) { this.at = this.steps.indexOf(step); }

  // In its loader now: the first step of those done there that's left.
  inLoader() { this.at = Math.max(this.at, this.steps.indexOf("loader") + 1); }

  // The steps from here on, for what was found and the files there are.
  plan(l) {
    const inside = [...wants(), ...(clip ? ["clip"] : [])];  // (done in the loader, before a new firmware)
    const app = file && !(this.skip && this.current()) ? APP_STEPS : [];
    const going = inside.length || app.length ? ["restart", "loader", ...inside, ...(app.length ? app : ["leave"])] : [];
    this.saved = "";
    let first = [], last = [];
    if (ldrFile && l.kind === "app" && l.ldrRoom) first = l.loader === ldrFile.version && this.skip ? [] : LDR_STEPS;
    else if (ldrFile && app.length && !inside.length) last = LDR_STEPS;
    else if (ldrFile && app.length) throw new Error("Its loader can't do that yet: update the firmware and loader first, then do the rest.");
    else if (ldrFile) throw new Error(l.kind === "loader" ? "It's in its loader, which can't write itself: start its firmware first." : "Its firmware can't write the loader yet: choose the firmware file too, or a USB flash.");
    this.steps = ["look", ...first, ...going, ...last];
    if (l.kind === "loader" && going.length) this.inLoader();
    else this.at = 1;
  }

  // --- the steps
  // One step from the one that's next. (Checking goes with writing, and a firmware's start too: the node does them by
  // itself once it has everything.)
  async step() {
    switch (this.now) {
    case "look": {
      const l = await this.back(this.device || this.ldr, "Connecting…", 20000);
      if (l.kind === "loader" && !l.same) { this.ldr = l.device; if (this.device === l.device) this.device = null; }
      this.say(this.state());
      if (!chosen()) return;
      this.fits();
      this.plan(l);
      if (this.done) { this.say(`It already has ${[file, ldrFile].filter(Boolean).map(f => f.version).join(" and loader ")}.`, "ok"); l.device.gatt.disconnect(); }
      return;
    }
    case "lwrite": await this.writeLoader(); return;
    case "restart": {
      const l = this.link?.kind === "app" ? this.link : await this.back(this.device, "Connecting…", 20000);
      if (l.kind === "loader") { this.inLoader(); return; }
      await this.clock(l);
      if (!l.loader || l.loader === "-") throw new Error(l.ldrRoom ? "It has no whole update loader: choose the loader file too." : "This node has no update loader yet. It needs one USB flash of a current build first.");
      this.fits();
      if (this.steps.includes("write")) this.newer(l);
      this.say("Restarting into its loader…");
      await l.cmd.writeValueWithResponse(new Uint8Array([OP_LOADER, ...new TextEncoder().encode("LOAD")])).catch(e => {
        if (this.link === l) throw e;  // (one that restarted before answering did what was asked)
      });
      if (!await this.leaves(8000)) throw new Error("It didn't restart. It refuses on a low battery: charge it, or plug in USB, and try again.");
      this.same = l.same;
      this.go("loader");
      this.say("It's restarting into its loader.");
      return;
    }
    case "loader": {
      const device = this.same ? this.device : this.ldr;
      if (!device) throw new NeedPick(`Its loader is an older one, with an address of its own: choose "Update ${this.id || "…"}" too.`);
      const l = await this.back(device, "Connecting to its loader…");
      if (l.kind !== "loader") { this.go("restart"); throw new Error("It came back as its normal firmware, not the loader. Its battery may be low."); }
      this.at++;
      this.say(this.state());
      return;
    }
    case "slog": await this.readLog(); this.at++; return;
    case "tline": await this.readRaw([["timeline", TIMELINE]]); this.at++; return;
    case "crash": await this.readRaw([["coredump", COREDUMP], ["wdtdump", WDTDUMP]]); this.at++; return;
    case "rtc": await this.readRaw([["rtc", RTC]]); this.at++; return;
    case "dump": await this.readAll(); this.at++; return;
    case "clip": await this.writeClip(); this.at++; return;
    case "leave": {
      const l = await this.inside();
      if (!l.status.appOk) throw new Error("It has no whole firmware to start: write one.");
      this.say("Starting its firmware…");
      await l.ctl.writeValueWithResponse(new Uint8Array([CTL.START_APP])).catch(e => { if (this.link === l) throw e; });
      if (!await this.leaves(5000)) throw new Error("It didn't start its firmware.");
      this.at++;
      this.say(`Done. ${this.saved}`, "ok");
      return;
    }
    case "write": await this.write(); this.go("confirm"); return;
    case "confirm": {
      if (!this.device) { this.at++; this.steps.length = this.at; this.say(`Written and checked: it's starting ${this.sent.version}. (Add it again to see it running.)`, "ok"); return; }
      await sleep(3000);
      const l = await this.back(this.device, "Written and checked. Waiting for it to come back…");
      if (l.kind === "loader") { this.go("write"); throw new Error(`The new firmware didn't start properly${l.why ? `: ${l.why}` : ""}. It's in its loader again.`); }
      if (!l.version.startsWith(`git:${this.sent.version} `)) { this.go("restart"); throw new Error(`It's running ${l.version}, not what was sent.`); }
      this.at++;
      if (this.done) this.over(`Done: running ${this.sent.version}. ${this.saved}`.trim());
    }
    }
  }
  over(msg) {
    this.say(msg, "ok");
    this.link?.device.gatt.disconnect();  // (its connection is of no more use here)
  }

  // What's to know about it before anything is written.
  state() {
    const l = this.link;
    if (l?.kind !== "loader") return "";
    if (!l.status.appOk) return "It has no whole firmware (an update was cut off, or it's damaged): it needs one written to work again.";
    return l.app === "crashed" ? `Its firmware, ${l.version}, was reset before it had run for 10 s${l.why ? `: ${l.why}` : ""}.` : "";
  }

  fits() {
    for (const f of [file, ldrFile]) if (f && this.board && this.board !== f.board) throw new Error(`The file is for ${f.board}, and this is a ${this.board}.`);
    const pt = this.link?.parts;
    const need = { slog: SCANLOG, tline: TIMELINE, crash: COREDUMP, rtc: RTC, dump: FLASH };
    if (pt && wants().some(k => !pt[need[k]]?.r)) throw new Error("Its loader can't download all of that yet: choose its loader file too, or untick what to download.");
    if (pt && clip && !pt[AUDIO]?.w) throw new Error("Its loader can't write a sound clip, or the board has no room for one.");
    if (pt && clip && clip.bytes.length > pt[AUDIO].size) throw new Error(`The clip is larger than its ${kb(pt[AUDIO].size)}.`);
    if (file && this.link?.room && file.bytes.length > this.link.room) throw new Error(`The file is larger than the app's ${kb(this.link.room)}.`);
    if (ldrFile && this.link?.ldrRoom && ldrFile.bytes.length > this.link.ldrRoom) throw new Error(`The loader is larger than its ${kb(this.link.ldrRoom)}.`);
  }
  // It already runs the file's version.
  current() { return !!file && this.link?.kind === "app" && this.link.version.startsWith(`git:${file.version} `); }
  // Older by when they were built: asked about first.
  newer(l) {
    if (this.okOlder === file || !(file.at < l.at)) return;
    throw new Older(`The file is older than what it has: built ${file.built}, and it has ${l.version.split(" ")[0].replace("git:", "")}, built ${l.built}.`);
  }

  // Sends a file until it's all there, from the start again after a lost link (what was cut off isn't kept).
  async sendAll(l, f, step, kind, begin, room) {
    for (;;) {
      try {
        this.go(step);
        this.part = 0;
        this.say("Starting…");
        await (kind === "loader" ? readLoader(l) : readApp(l));  // (again: the MTU may have been agreed after connecting)
        await this.send(l, f.bytes, begin, room);
        return l;
      } catch (e) {
        if (this.link === l || this.stopping) { this.go(step); throw e; }
        if (step === "write" && l.status.written === f.bytes.length) return null;  // (all there: it may have gone to start the app)
        l = await this.back(l.device, "The connection went. Trying to get it back…");
        if (l.kind !== kind) { this.go(kind === "loader" ? "restart" : step); throw e; }
      }
    }
  }

  // Connected to its loader (again, if the link went).
  async inside() {
    const l = this.link?.kind === "loader" ? this.link : await this.back((this.same ? this.device : this.ldr) || this.device, "Connecting to its loader…");
    if (l.kind !== "loader") { this.go("restart"); throw new Error("It's back in its normal firmware."); }
    this.fits();
    return l;
  }

  // What network time it is, from the node's own frames (its heartbeat, each second), for the scan log's times: the
  // loader doesn't know. Not vital: without it the file has network times only.
  async clock(l) {
    if (!this.steps.includes("slog")) return;
    this.net = null;
    try {
      const c = await l.app.getCharacteristic(NET);
      const got = new Promise(ok => c.addEventListener("characteristicvaluechanged", e => {
        const dv = e.target.value;
        if (dv.byteLength >= 6 && dv.getUint32(2, true)) { this.net = { wall: Date.now(), net: dv.getUint32(2, true) }; ok(); }
      }));
      await c.startNotifications();
      await c.writeValueWithResponse(new Uint8Array([2, 1, 0, 0, 0, 0, 0xB1, 0xB0, 2, 0]));  // (a hello, as a passive page)
      await Promise.race([got, sleep(3000)]);
    } catch (e) { console.warn("network time:", e.message); }
  }

  // Reads a partition whole, a stretch at a time, going on from where it got to after a gap or a lost link.
  async readPart(sub, what) {
    let l = await this.inside();
    const size = l.parts[sub].size, out = new Uint8Array(size).fill(0xFF), t0 = Date.now();
    let at = 0, tries = 0, sent = 0;
    while (at < size) {
      this.check();
      at -= at % 4;  // (it reads whole words: a frame that went missing can leave it between)
      const from = at, end = Math.min(size, at - at % PACK_BLOCK + READ_AT_ONCE);
      let over = false, last = Date.now(), refused = false, pk = null;  // pk: the packed block coming in: { b, got }
      l.onFrame = dv => {
        const k = dv.getUint8(0), off = dv.getUint32(1, true);
        last = Date.now();
        sent += dv.byteLength;
        if (k === FR.END) { over = true; refused = off === 0xffffffff; }
        else if (off === at && k === FR.PACKED) {
          const p = dv.getUint16(7, true);
          if (!p) pk = { b: new Uint8Array(dv.getUint16(5, true)), got: 0 };
          if (!pk || pk.got !== p) return;  // (one went missing)
          pk.b.set(new Uint8Array(dv.buffer, dv.byteOffset + 9, dv.byteLength - 9), p);
          pk.got += dv.byteLength - 9;
          if (pk.got < pk.b.length) return;
          const u = unpack(pk.b, Math.min(end, at - at % PACK_BLOCK + PACK_BLOCK) - at);
          pk = null;
          if (u) { out.set(u, at); at += u.length; }
        }
        else if (off === at) {  // (else one went missing: asked for again from there)
          if (k === FR.DATA) { out.set(new Uint8Array(dv.buffer, dv.byteOffset + 5, dv.byteLength - 5), at); at += dv.byteLength - 5; }
          else at += dv.getUint32(5, true);
        }
        if (over && this.wake) this.wake();
      };
      const q = new DataView(new ArrayBuffer(l.packs ? 11 : 10));
      if (l.packs) q.setUint8(10, 1);
      q.setUint8(0, CTL.READ); q.setUint8(1, sub); q.setUint32(2, at, true); q.setUint32(6, end - at, true);
      try {
        await l.ctl.writeValueWithResponse(q);
        while (!over && this.link === l && !this.stopping && Date.now() - last < 5000) {
          await this.statusIn(l, 250);
          const secs = (Date.now() - t0) / 1000;
          this.part = at / size;
          this.say(`${what}: ${kb(at)} of ${kb(size)}${secs > 2 ? `, ${(at / 1024 / secs).toFixed(0)} KB/s, about ${Math.ceil((size - at) / (at / secs || 1))} s left` : ""}`);
        }
      } catch (e) { if (this.link === l) throw e; }
      l.onFrame = null;
      if (this.stopping) { if (this.link === l) await l.ctl.writeValueWithResponse(new Uint8Array([CTL.STOP])).catch(() => {}); this.check(); }
      if (refused) throw new Error("The loader refused to read it.");
      if (this.link !== l) l = await this.inside();
      tries = at > from ? 0 : tries + 1;
      if (tries > 5) throw new Error("Its answers stopped coming.");
    }
    this.sentFor = [size, sent];  // (bytes, and what came over the air for them)
    return out;
  }

  // The scan log as the control page saves it (docs/slog.js): its sectors in order, each cut to what's used, of the
  // log that's going (a new one starts at each Erase).
  async readLog() {
    const u = await this.readPart(SCANLOG, "Scan log"), dv = new DataView(u.buffer), got = [];
    for (let a = 0; a + 4096 <= u.length; a += 4096) {
      if (dv.getUint32(a, true) !== 0x31474C53) continue;  // "SLG1"
      let p = u[a + 14] >= 3 ? 24 : 16;
      while (p + 2 <= 4096 && u[a + p] !== 0xFF && p + 2 + u[a + p + 1] <= 4096) p += 2 + u[a + p + 1];
      got.push({ seq: dv.getUint32(a + 4, true), epoch: dv.getUint32(a + 8, true), b: u.subarray(a, a + p) });
    }
    got.sort((x, y) => x.seq - y.seq);
    const now = got.length && got[got.length - 1].epoch, s = got.filter(x => x.epoch === now).map(x => x.b);
    if (!s.length) { this.saved = "Its scan log is empty."; return; }
    const f = new Uint8Array(22 + s.reduce((n, b) => n + 2 + b.length, 0)), v = new DataView(f.buffer);
    f.set(new TextEncoder().encode("SLOGFILE"));
    v.setUint16(8, parseInt(this.id, 16), true);
    v.setFloat64(10, this.net ? this.net.wall : NaN, true);
    v.setUint32(18, this.net ? this.net.net : 0, true);
    let p = 22;
    for (const b of s) { v.setUint16(p, b.length, true); f.set(b, p + 2); p += 2 + b.length; }
    const name = `scanlog-${this.id}-${stamp()}.bin`;
    this.keep(name, f, `${this.net ? "" : " The node's time wasn't known, so it has no clock times."}`);
  }
  // Saves a file, and says so at the end.
  keep(name, bytes, more = "") {
    const a = document.createElement("a");
    a.href = URL.createObjectURL(bytes instanceof Blob ? bytes : new Blob([bytes]));
    a.download = name;
    a.click();
    setTimeout(() => URL.revokeObjectURL(a.href), 60000);
    this.file = bytes;
    this.saved = `${this.saved} Saved ${name} (${kb(bytes.size ?? bytes.length)}).${more}`.trim();
    this.say(this.saved);
  }
  // Partitions as they are (tools/bench reads them), blank ones left out.
  async readRaw(list) {
    for (const [name, sub] of list) {
      const u = await this.readPart(sub, name);
      if (u.every(x => x === 0xFF)) this.saved = `${this.saved} Its ${name} is empty.`.trim();
      else this.keep(`${name}-${this.id}-${stamp()}.bin`, u);
    }
  }
  // The raw image: the files tools/bench/dumpall.py makes, zipped.
  async readAll() {
    const rtc = await this.readPart(RTC, "RTC memory"), u = await this.readPart(FLASH, "Flash");
    const files = [["lp_ram.bin", rtc], ["flash_full.bin", u]], dv = new DataView(u.buffer);
    for (let a = 0x8000; a < 0x8C00 && dv.getUint16(a, true) === 0x50AA; a += 32) {  // (the partition table)
      const n = text(u.subarray(a + 12, a + 28)).split("\0")[0], at = dv.getUint32(a + 4, true);
      if (["nvs", "scanlog", "wdtdump", "coredump", "timeline"].includes(n)) files.push([`${n}.bin`, u.subarray(at, at + dv.getUint32(a + 8, true))]);
    }
    this.say("Making the zip…");
    this.keep(`dump-${this.id}-${stamp()}.zip`, await zip(files));
  }

  async writeClip() {
    const l = await this.inside(), begin = new DataView(new ArrayBuffer(10));
    begin.setUint8(0, CTL.WRITE); begin.setUint8(1, AUDIO);
    begin.setUint32(2, clip.bytes.length, true); begin.setUint32(6, crc32(clip.bytes), true);
    await this.sendAll(l, clip, "clip", "loader", begin, WINDOW);
    this.saved = `${this.saved} Its sound clip is written.`.trim();
    this.say(this.saved);
  }

  async write() {
    const l = this.link?.kind === "loader" ? this.link : await this.back((this.same ? this.device : this.ldr) || this.device, "Connecting to its loader…");
    if (l.kind !== "loader") { this.go("restart"); throw new Error("It's back in its normal firmware."); }
    this.fits();
    if (l.status.appOk) this.newer(l);
    this.sent = file;
    try {
      await this.sendAll(l, file, "write", "loader", [], WINDOW);
    } catch (e) {
      if (this.link) await readLoader(this.link).catch(() => {});
      throw e;
    }
    this.go("start");
    this.say("Starting the new firmware…");
    if (!await this.leaves(5000)) this.link?.device.gatt.disconnect();
  }

  async writeLoader() {
    const l = this.link?.kind === "app" ? this.link : await this.back(this.device, "Connecting…", 20000);
    if (l.kind !== "app") throw new Error("It's in its loader, which can't write itself: start its firmware first.");
    if (!l.ldrRoom) throw new Error("Its firmware can't write the loader yet: update it first.");
    this.fits();
    const f = ldrFile, desc = f.bytes.subarray(288, 320);
    for (const until = Date.now() + 25000;;) {
      try { await this.sendAll(l, f, "lwrite", "app", desc, APP_WINDOW); break; } catch (e) {
        if (e.code !== 9 || Date.now() > until) throw e;
        this.say("Its firmware is on trial for its first 10 s. Waiting…");
        await sleep(3000);
        this.check();
      }
    }
    await readApp(this.link);
    this.go("lcheck");
    this.at++;
    if (this.link.loader !== f.version) throw new Error(`Its loader says ${this.link.loader}, not what was sent.`);
    if (this.done) this.over(`Done: ${file ? `running ${file.version}, with ` : ""}loader ${f.version}.`);
    else this.say("Its loader is written and checked.");
  }

  // The next status, or null after ms (or when the link goes).
  statusIn(l, ms) {
    return new Promise(done => {
      const t = setTimeout(() => { this.wake = null; done(null); }, ms);
      this.wake = () => { clearTimeout(t); this.wake = null; done(l.status); };
    });
  }

  async send(l, bytes, begin, room) {
    let dv = new DataView(new ArrayBuffer(5 + (begin.length || 0)));
    if (begin.length) new Uint8Array(dv.buffer).set(begin, 5);
    dv.setUint8(0, CTL.BEGIN);
    dv.setUint32(1, bytes.length, true);
    if (begin instanceof DataView) dv = begin;  // (a partition's own)
    await l.ctl.writeValueWithResponse(dv);
    l.status = parseStatus(await l.ctl.readValue());  // (not the last try's)
    const until = Date.now() + 10000;
    while (l.status.state !== ST.RECEIVING) {
      if (this.link !== l) throw new Error("The connection went.");
      if (l.status.state === ST.FAILED) throw Object.assign(new Error(ERR[l.status.err] || `Error ${l.status.err}.`), { code: l.status.err });
      if (Date.now() > until) throw new Error("The loader didn't answer.");
      if (!await this.statusIn(l, 500) && this.link === l) l.status = parseStatus(await l.ctl.readValue());
    }
    const chunk = Math.min(512, l.mtu - 3) - 4, t0 = Date.now();
    const buf = new Uint8Array(4 + chunk), head = new DataView(buf.buffer);
    let at = 0, resend = l.status.resend, moved = Date.now(), last = -1, fails = 0;
    for (;;) {
      const s = l.status;
      if (this.link !== l) throw new Error("The connection went.");
      if (s.state === ST.DONE) return;
      if (s.state === ST.FAILED) throw new Error(ERR[s.err] || `Error ${s.err}.`);
      if (this.stopping) {
        await l.ctl.writeValueWithResponse(new Uint8Array([CTL.STOP]));
        for (let i = 0; i < 10 && this.link === l && l.status.state === ST.RECEIVING; i++) await this.statusIn(l, 500);
        throw new Stopped("Stopped.");
      }
      if (s.resend !== resend) { resend = s.resend; at = s.next; }
      if (s.state === ST.CHECKING && !this.now.endsWith("check") && this.now !== "clip") this.go(l.kind === "loader" ? "check" : "lcheck");
      if (s.written !== last) {
        last = s.written;
        moved = Date.now();
        const secs = (moved - t0) / 1000, rate = s.written / Math.max(secs, 0.1);
        this.part = s.written / bytes.length;
        this.say(s.state === ST.CHECKING ? "Checking it…" : `${kb(s.written)} of ${kb(bytes.length)}` +
          (secs > 2 && s.written ? `, ${(rate / 1024).toFixed(0)} KB/s, about ${Math.ceil((bytes.length - s.written) / rate)} s left` : ""));
      }
      if (s.state === ST.RECEIVING && at < bytes.length && at - s.written < room) {
        const n = Math.min(chunk, bytes.length - at);
        head.setUint32(0, at, true);
        buf.set(bytes.subarray(at, at + n), 4);
        try {
          await l.data.writeValueWithoutResponse(buf.slice(0, 4 + n));
          at += n;
          fails = 0;
        } catch (e) {  // (Chrome refuses one now and then with its queue full)
          if (this.link === l && ++fails > 50) throw e;
          await sleep(20);
        }
        continue;
      }
      await this.statusIn(l, STALL_MS);
      if (this.link === l && l.status.state === ST.RECEIVING && Date.now() - moved > STALL_MS) {
        l.status = parseStatus(await l.ctl.readValue());
        at = l.status.next;
        resend = l.status.resend;
        moved = Date.now();
      }
    }
  }

  // Runs one step, or all that are left. skip: added with "as soon as it's added", so what it has already isn't
  // written again.
  async run(all, skip = false) {
    if (this.running) return;
    this.running = true;
    this.skip = skip;
    this.stopping = this.pick = this.failed = this.older = this.sure = false;
    if (this.done) this.at = 0;
    render();
    wakeLock();
    try {
      do {
        await this.step();
        if (!chosen()) { if (!this.msg) this.say("Choose a file, or something to download."); break; }
        this.check();
      } while (all && !this.done);
    } catch (e) {
      if (e instanceof NeedPick) this.pick = true;
      else if (e instanceof Older) this.older = true;
      else if (!(e instanceof Stopped)) this.failed = true;
      const more = this.link?.kind === "loader" && !this.link.status.appOk ? this.state() : "";
      this.say(e.message + (more ? ` ${more}` : ""), this.pick || this.older ? "warn" : e instanceof Stopped && !more ? "" : "bad");
    }
    this.running = this.stopping = this.sure = false;
    wakeLock();
    render();
  }

  // Other files: what was done with the last ones doesn't count.
  fresh() {
    if (this.done || this.steps[this.at] !== "look") this.say("");
    this.steps = ["look"];
    this.at = 0;
    this.failed = this.older = this.pick = false;
  }

  // Stop, asked about once it would leave something half written. (Not a dialog: the page would stand still under it,
  // and the node gives up after 20 s without data.)
  stop(sure) {
    const l = this.link, half = l?.status && l.status.state === ST.RECEIVING && l.status.written;
    if (half && !sure) { this.sure = true; this.render(); return; }
    this.sure = false;
    this.stopping = true;
    if (this.wake) this.wake();
    this.render();
  }

  async startApp() {
    const l = this.link;
    if (this.running || l?.kind !== "loader") return;
    this.running = true;
    render();
    try {
      await l.ctl.writeValueWithResponse(new Uint8Array([CTL.START_APP])).catch(e => { if (this.link === l) throw e; });
      if (await this.leaves(5000)) { this.fresh(); this.say("It's starting the firmware it had."); }
      else this.say("It didn't start: its firmware may be broken. Write it again.", "bad");
    } catch (e) { this.say(`That didn't work: ${e.message}`, "bad"); }
    this.running = false;
    render();
  }

  async pickLoader() {
    const device = await choose({ filters: [{ name: `Update ${this.id}` }], optionalServices: BOTH });
    if (!device) return;
    this.ldr = device;
    this.run(this.whole);
  }

  remove() {
    this.link?.device.gatt.disconnect();
    nodes.splice(nodes.indexOf(this), 1);
    this.el.remove();
    render();
  }

  // --- what shows
  say(msg, cls = "") { this.msg = msg; this.cls = cls; this.render(); }
  build() {
    const e = this.el = document.createElement("div");
    e.className = "node";
    e.innerHTML = `<div class="head"><b></b><span class="note"></span></div>
      <ol class="steps"></ol>
      <div class="what note"></div><div class="msg" role="status"></div>
      <div class="row sure"><span class="msg bad"></span><button data-do="surestop" class="danger">Stop anyway</button><button data-do="goon">Keep going</button></div>
      <div class="row"><button data-do="all" class="primary">Update</button><button data-do="next"></button>
        <button data-do="pick" class="primary"></button><button data-do="anyway" class="danger">Write the older one</button><button data-do="stop">Stop</button>
        <button data-do="app">Leave it as it is, start its firmware</button><button data-do="remove">Remove</button></div>`;
    e.addEventListener("click", ev => {
      const d = ev.target.closest("button")?.dataset.do;
      if (d === "all" || d === "next") { this.whole = d === "all"; this.run(this.whole); }
      else if (d === "anyway") { this.okOlder = file; this.run(this.whole); }
      else if (d === "pick") this.pickLoader();
      else if (d === "stop") this.stop(false);
      else if (d === "surestop") this.stop(true);
      else if (d === "goon") { this.sure = false; this.render(); }
      else if (d === "app") this.startApp();
      else if (d === "remove") this.remove();
    });
    $("nodes").append(e);
  }
  render() {
    const q = d => this.el.querySelector(`[data-do=${d}]`), l = this.link, i = this.at, done = this.done, now = this.now;
    const planned = this.steps.length > 1, waits = this.pick || this.older;
    this.el.querySelector("b").textContent = this.name;
    this.el.querySelector(".head .note").textContent = [this.board, l?.kind === "loader" ? "in its update loader" : l?.version?.split(" ")[0].replace("git:", ""),
      l?.kind === "app" && l.built ? `built ${l.built}` : "", l ? "" : "not connected"].filter(Boolean).join(" · ");
    const ol = this.el.querySelector(".steps"), key = this.steps.join();
    if (ol.dataset.key !== key) { ol.dataset.key = key; ol.innerHTML = this.steps.map((s, k) => `<li title="${k + 1}. ${STEPS[s]}"></li>`).join(""); }
    [...ol.children].forEach((x, k) => {
      x.className = k < i ? "done" : k === i && this.running ? "now" : k === i && this.failed ? "bad" : "";
      x.style.setProperty("--p", `${(this.steps[k].endsWith("write") || k === i && (GET.includes(now) || now === "clip")) ? this.part * 100 : 0}%`);
    });
    this.el.querySelector(".what").textContent = done ? "" : planned ? `Step ${i + 1} of ${this.steps.length}: ${STEPS[now]}` : STEPS[now];
    const m = this.el.querySelector(".msg");
    m.textContent = this.msg; m.className = `msg ${this.cls}`; m.hidden = !this.msg;
    const sure = this.el.querySelector(".sure");
    sure.hidden = !this.sure || !this.running;
    sure.firstElementChild.textContent = now === "clip" ? "Are you sure? Its sound clip is half written, so it won't play until one is written whole."
      : now === "lwrite" ? "Are you sure? Its update loader is half written, so it can't be updated until one is written whole. Its firmware runs on."
      : "Are you sure? Its firmware is half written: the node won't work until one is written whole.";
    q("all").hidden = this.running || waits;
    q("all").textContent = this.failed ? "Try again" : done ? "Again" : i > 1 ? "Finish" : file || ldrFile ? "Update" : "Start";
    q("all").disabled = !chosen();
    q("next").hidden = this.running || waits || done;
    q("next").textContent = `Only ${planned ? `step ${i + 1}: ` : ""}${STEPS[now]}`;
    q("next").disabled = now !== "look" && !chosen();
    q("pick").hidden = this.running || !this.pick;
    q("pick").textContent = `Choose Update ${this.id || "…"}`;
    q("anyway").hidden = this.running || !this.older;
    q("stop").hidden = !this.running || this.sure;
    q("stop").disabled = this.stopping || ["check", "start", "lcheck"].includes(now);  // (from there it goes on by itself)
    q("app").hidden = this.running || l?.kind !== "loader" || !l.status.appOk;
    q("remove").hidden = this.running;
  }
}

async function readApp(l) {
  const fw = text(await l.fw.readValue()).split("\n");
  let date, time;
  [l.version, date, time, l.board, l.loader, l.id] = fw;
  l.built = `${date} ${time}`;
  l.at = Date.parse(l.built);
  l.same = fw[6] === "1";
  if (!l.ldrRoom) return;
  l.mtu = +text(await l.info.readValue()).split("\n")[2];
  l.status = parseStatus(await l.ctl.readValue());
}

async function readLoader(l) {
  const t = text(await l.info.readValue()).split("\n");
  [l.board, l.id, l.loader, l.version, l.app] = t;
  l.room = +t[5];
  l.mtu = +t[6];
  l.why = RESET[+t[7]];
  l.same = t[8] === "1";
  l.built = t[9] || "";
  l.at = Date.parse(l.built);
  l.packs = /\blz\b/.test(t[10] || "");  // it can send what's read packed
  l.parts = {};  // by subtype: what it reads and writes, and its size
  for (const m of (t[10] || "").matchAll(/([0-9a-f]{2})(r?)(w?):(\d+)/g)) l.parts[parseInt(m[1], 16)] = { r: !!m[2], w: !!m[3], size: +m[4] };
  l.status = parseStatus(await l.ctl.readValue());
}

function parseStatus(dv) {
  return { state: dv.getUint8(0), err: dv.getUint8(1), resend: dv.getUint8(2), appOk: !!dv.getUint8(3),
           size: dv.getUint32(4, true), next: dv.getUint32(8, true), written: dv.getUint32(12, true) };
}

// ---- adding nodes ------------------------------------------------------------------

const BOTH = [APP.svc, LDR.svc];
async function choose(options) {
  say("add-msg");
  try {
    return await bt.requestDevice(options);
  } catch (e) {
    if (e.name !== "NotFoundError") say("add-msg", `Couldn't choose a node: ${e.message}`, "bad");  // (NotFound: closed without choosing)
    return null;
  }
}
$("add").onclick = async () => {
  const device = await choose({ filters: BOTH.map(s => ({ services: [s] })), optionalServices: BOTH });
  if (!device) return;
  let n = nodes.find(x => x.device === device || x.ldr === device);
  // (an older loader chosen here, for a node that waits for it)
  const w = !n && nodes.find(x => x.pick && device.name === `Update ${x.id}`);
  if (w) { w.ldr = device; w.run(w.whole); return; }
  if (!n) nodes.push(n = new Node(device));
  if (n.running) return;
  if (n.done || n.failed) n.fresh();
  n.whole = $("auto").checked && !!(file || ldrFile || clip || picked);  // (nothing chosen: only looked at)
  n.run(n.whole, true);
};
$("all").onclick = () => { for (const n of waiting()) { n.whole = true; n.run(true, true); } };
const waiting = () => nodes.filter(n => !n.running && !n.pick && !n.older && !n.done);

// The screen stays on while any node is at it.
let lock = null;
async function wakeLock() {
  const want = nodes.some(n => n.running);
  if (want && !lock) {
    lock = navigator.wakeLock?.request("screen").catch(() => null) || Promise.resolve(null);
  } else if (!want && lock) {
    const l = lock;
    lock = null;
    (await l)?.release().catch(() => {});
  }
}
document.addEventListener("visibilitychange", () => {  // (the browser lets go of it when the page is hidden)
  if (document.visibilityState === "visible" && lock) { lock = null; wakeLock(); }
});

function render() {
  showFile();
  $("add").disabled = !bt;
  $("all").hidden = waiting().length < 2;
  $("all").disabled = !chosen();
  $("all").textContent = `Start all ${waiting().length}`;
  for (const n of nodes) n.render();
}

// ---- ?demo: simulated nodes ---------------------------------------------------------------
// At the level of Web Bluetooth's objects, so everything above runs as with real ones. Each Add gives the next of four.
// ?demo=<fault> gives the first one something that goes wrong: lost (chunks go missing), cut (the link goes half way),
// board (it's a XIAO), old (no loader), oldldr (a loader with its own address), crash (the new firmware doesn't start
// properly), low (a low battery), newer (it has a newer one). &loader: a loader file too; &loader=only: just that.
function demoNode(id, fault) {
  const enc = s => new DataView(new TextEncoder().encode(s).buffer);
  const board = fault === "board" ? "xiao_c6" : "b43", ldrGo = x => setTimeout(x, 1);
  let same = fault !== "oldldr", ldrVer = "c2507fa078", version = "c2507fa078", elf = "1a2b3c4d5e", mode = "app", crashed = false, cuts = fault === "cut" ? 1 : 0, away = 0;
  class Chr extends EventTarget {
    constructor(h) { super(); this.h = h; }
    async readValue() { await sleep(20); return this.h.read(); }
    async writeValueWithResponse(v) { await sleep(20); this.h.write(new Uint8Array(v.buffer || v)); }
    async writeValueWithoutResponse(v) { await sleep(2); this.h.write(v); }
    async startNotifications() { this.h.on = v => { this.value = v; this.dispatchEvent(new Event("characteristicvaluechanged")); }; }
  }
  class Device extends EventTarget {
    constructor(name, takes) {
      super();
      this.name = name;
      const dev = this;
      this.gatt = {
        connected: false,
        async connect() {
          await sleep(300);
          if (!takes(mode) || Date.now() < away) throw new Error("Bluetooth Device is no longer in range.");
          this.connected = true;
          const kind = mode, c = kind === "app" ? appChrs() : ldrChrs(dev);
          return { async getPrimaryService(u) {
            if (u !== (kind === "app" ? APP.svc : LDR.svc) && (fault === "old" || fault === "oldldr" && kind !== "app")) throw new Error("No Services matching UUID.");
            return { async getCharacteristic(x) { return c[x]; } };
          } };
        },
        disconnect() { if (this.connected) { this.connected = false; dev.dispatchEvent(new Event("gattserverdisconnected")); } },
      };
    }
  }
  const go = (from, to) => setTimeout(() => { mode = to; away = Date.now() + 1500; from.gatt.disconnect(); }, 500);
  // The others: made-up bytes, blank crash dumps, and a flash with a partition table and the scan log in it.
  const demoPart = sub => {
    const u = new Uint8Array({ [TIMELINE]: 16384, [NVS]: 4096, [COREDUMP]: 4096, [WDTDUMP]: 4096, [FLASH]: 196608, [RTC]: 16384 }[sub]).fill(sub === COREDUMP || sub === WDTDUMP || sub === FLASH ? 0xFF : sub);
    if (sub === FLASH) {
      const y = new DataView(u.buffer);
      [["nvs", 0x9000, 0x1000], ["scanlog", 0x10000, 0x20000]].forEach(([n, o, l], i) => { const a = 0x8000 + 32 * i; y.setUint16(a, 0x50AA, true); y.setUint32(a + 4, o, true); y.setUint32(a + 8, l, true); u.fill(0, a + 12, a + 32); u.set(new TextEncoder().encode(n), a + 12); });
      u.fill(7, 0x9000, 0xA000);
      u.set(demoLog, 0x10000);
    }
    return u;
  };
  // A scan log that has gone round: 32 sectors, the newest in the middle, some of an older log.
  const demoLog = new Uint8Array(131072).fill(0xFF);
  for (let k = 0; k < 28; k++) {
    const a = 4096 * ((k + 10) % 32), y = new DataView(demoLog.buffer, a);
    y.setUint32(0, 0x31474C53, true); y.setUint32(4, 100 + k, true); y.setUint32(8, k < 3 ? 1 : 2, true); y.setUint16(12, parseInt(id, 16), true); demoLog[a + 14] = 3; demoLog[a + 15] = 0;
    y.setBigInt64(16, BigInt(1e6 + k * 60000), true);
    for (let p = 24, n = 0; p + 6 <= (k === 27 ? 2000 : 4096); p += 6, n++) demoLog.set([2, 4, 90, 1, 1, n & 127], a + p);
  }
  const app = new Device(`Button-${id}`, m => m === "app" || same);
  const loader = same ? app : new Device(`Update ${id}`, m => m === "loader" && !same);
  const appChrs = () => ({
    [APP.fw]: new Chr({ read: () => enc(`git:${version} elf:${elf}\nDec ${fault === "newer" ? 29 : 24} 2026\n15:04:05` + (fault === "old" ? "" : `\n${board}\n${ldrVer}\n${id}\n${+same}`)) }),
    [APP.cmd]: new Chr({ write: v => { if (v[0] === OP_LOADER && fault !== "low") go(app, "loader"); } }),
    ...ldrWriter(),
  });
  // The app writing its loader (src/update.c).
  const ldrWriter = () => {
    const netChr = new Chr({ write: () => setTimeout(() => netChr.h.on && netChr.h.on(new DataView(Uint8Array.from([2, 3, 0, 0, 32, 0]).buffer)), 300) });
    const s = { state: 0, err: 0, resend: 0, size: 0, next: 0 };
    const b = () => { const d = new DataView(new ArrayBuffer(16)); [s.state, s.err, s.resend, 1].forEach((x, i) => d.setUint8(i, x)); [s.size, s.next, s.next].forEach((x, i) => d.setUint32(4 + 4 * i, x, true)); return d; };
    const tell = () => { if (app.gatt.connected && ctl.h.on) ctl.h.on(b()); };
    let im = null, told = 0;
    const ctl = new Chr({ read: b, write: v => {
      if (v[0] !== 1) { s.state = ST.FAILED; s.err = 7; return tell(); }
      s.size = new DataView(v.buffer).getUint32(1, true); s.next = told = 0; im = new Uint8Array(s.size); s.err = 0; s.state = ST.RECEIVING; tell();
    } });
    return { [NET]: netChr, [LDR.info]: new Chr({ read: () => enc("app\n655360\n247") }), [LDR.ctl]: ctl, [LDR.data]: new Chr({ write: v => ldrGo(() => {
      const off = new DataView(v.buffer).getUint32(0, true);
      if (s.state !== ST.RECEIVING || off !== s.next) return;
      im.set(v.subarray(4), off); s.next += v.length - 4;
      if (s.next - told >= 1024) { told = s.next; tell(); }
      if (s.next === s.size) { s.state = ST.CHECKING; tell(); setTimeout(() => { s.state = ST.DONE; ldrVer = parseImage("", im.buffer).version; same = true; tell(); }, 400); }
    }) }) };
  };
  let st, img, rx;
  const reset = () => { st = { state: ST.IDLE, err: 0, resend: 0, appOk: true, size: 0, next: 0, written: 0 }; };
  reset();
  const bytes = () => {
    const d = new DataView(new ArrayBuffer(16));
    [st.state, st.err, st.resend, +st.appOk].forEach((x, i) => d.setUint8(i, x));
    [st.size, st.next, st.written].forEach((x, i) => d.setUint32(4 + 4 * i, x, true));
    return d;
  };
  const ldrChrs = dev => {
    const tell = () => { if (dev.gatt.connected && ctl.h.on) ctl.h.on(bytes()); };
    const fail = err => { st.state = ST.FAILED; st.err = err; tell(); };
    const flash = async () => {  // (the main task: a block at a time)
      const mine = rx;
      while (st.state === ST.RECEIVING && mine === rx) {
        const want = Math.min(4096, st.size - st.written);
        if (st.next - st.written < want) { await sleep(5); continue; }
        if (!st.written) {
          let p;
          try { p = parseImage("", img.buffer.slice(0, 4096)); } catch { return fail(1); }
          if (p.board !== board) return fail(3);
          st.appOk = false;
        }
        await sleep(40);
        if (mine !== rx || st.state !== ST.RECEIVING) return;
        st.written += want;
        if (cuts && st.written > st.size / 2) { cuts--; st.state = ST.FAILED; st.err = 7; dev.gatt.disconnect(); return; }
        if (st.written === st.size) st.state = ST.CHECKING;
        tell();
      }
      if (st.state !== ST.CHECKING) return;
      await sleep(400);
      st.state = ST.DONE; st.appOk = true;
      tell();
      const p = parseImage("", img.buffer);
      version = p.version;
      if (fault === "crash") { crashed = true; fault = ""; go(dev, "loader"); }
      else { crashed = false; go(dev, "app"); }
      setTimeout(reset, 600);
    };
    const ctl = new Chr({ read: bytes, write: v => {
      const d = new DataView(v.buffer);
      if (v[0] === CTL.BEGIN) {
        img = new Uint8Array(d.getUint32(1, true));
        rx = {};
        Object.assign(st, { state: ST.RECEIVING, err: 0, size: img.length, next: 0, written: 0 });
        setTimeout(() => { tell(); flash(); }, 50);
      } else if (v[0] === CTL.WRITE) {
        const n = d.getUint32(2, true), crc = d.getUint32(6, true);
        img = new Uint8Array(n);
        rx = {};
        Object.assign(st, { state: ST.RECEIVING, err: 0, size: n, next: 0, written: 0 });
        setTimeout(async () => {
          tell();
          while (st.state === ST.RECEIVING && st.written < n) { await sleep(20); if (st.next > st.written) { st.written = st.next; tell(); } }
          if (st.state !== ST.RECEIVING) return;
          if (crc32(img) === crc) { st.state = ST.DONE; tell(); } else fail(6);
        }, 50);
      } else if (v[0] === CTL.READ) {
        const src = v[1] === SCANLOG ? demoLog : demoPart(v[1]), from = d.getUint32(2, true), end = from + d.getUint32(6, true);
        (async () => {
          const fr = (k, off, body) => { const x = new Uint8Array(5 + body.length), y = new DataView(x.buffer); x[0] = k; y.setUint32(1, off, true); x.set(body, 5); if (dev.gatt.connected) ctl.h.on(y); };
          for (let a = from; a < end; a += 4096) {
            await sleep(15);
            if (!dev.gatt.connected) return;
            if (src[a] === 0xFF) { fr(FR.BLANK, a, [0, 16, 0, 0]); continue; }
            if (v[10] && !(a % PACK_BLOCK) && a + PACK_BLOCK <= end) {  // (packed as one run of literals)
              const n = PACK_BLOCK, b = src.subarray(a, a + n), x = [0xF0];
              let l = n - 15;
              for (; l >= 255; l -= 255) x.push(255);
              x.push(l, ...b);
              for (let k = 0; k < x.length; k += 486) if (!(fault === "lost" && Math.random() < 0.02)) fr(FR.PACKED, a, [x.length & 255, x.length >> 8, k & 255, k >> 8, ...x.slice(k, k + 486)]);
              a += n - 4096;
              continue;
            }
            if (cuts && a > 60000) { cuts--; dev.gatt.disconnect(); return; }
            for (let k = 0; k < 4096; k += 490) if (!(fault === "lost" && Math.random() < 0.02)) fr(FR.DATA, a + k, src.subarray(a + k, Math.min(a + k + 490, a + 4096)));
          }
          fr(FR.END, end, []);
        })();
      } else if (v[0] === CTL.STOP) { if (st.state === ST.RECEIVING) fail(7); }
      else if (v[0] === CTL.START_APP) go(dev, "app");
    } });
    let asked = false;
    return {
      [LDR.info]: new Chr({ read: () => enc([board, id, "c2507fa078", st.appOk ? version : "-", !st.appOk ? "none" : crashed ? "crashed" : "ok", 0x250000, 517, crashed ? 4 : 3, +same, "Dec 24 2026 15:04:05", ldrVer === "abcdef0123" || fault !== "noparts" ? "42r:131072 40w:1048576 41r:16384 02r:4096 03r:4096 43r:4096 f0r:196608 f1r:16384 lz" : ""].join("\n")) }),
      [LDR.ctl]: ctl,
      [LDR.data]: new Chr({ write: v => {
        const off = new DataView(v.buffer).getUint32(0, true);
        if (st.state !== ST.RECEIVING || (fault === "lost" && Math.random() < 0.01)) return;
        if (off === st.next) { img.set(v.subarray(4), off); st.next += v.length - 4; asked = false; }
        else if (!asked) { asked = true; st.resend++; tell(); }
      } }),
    };
  };
  return { app, loader };
}
function demoBluetooth(fault) {
  const sims = ["059A", "1052", "3D42", "5DFE"].map((id, i) => demoNode(id, i ? "" : fault));
  let k = 0;
  return { async requestDevice(o) {
    await sleep(200);
    const name = o.filters[0].name;  // (an older loader, asked for by name)
    return name ? sims.find(s => s.loader.name === name).loader : sims[k++ % sims.length].app;
  } };
}

// A made-up image for the demo, when no real file is picked.
function demoImage(loader) {
  const b = new Uint8Array(loader ? 120000 : 400000), dv = new DataView(b.buffer), put = (at, s) => b.set(new TextEncoder().encode(s), at);
  b[0] = 0xE9;
  dv.setUint16(12, CHIP_C6, true);
  dv.setUint32(32, 0xABCD5432, true);
  put(48, loader ? "abcdef0123" : "0123456789"); put(80, loader ? "button_loader" : "capture_button"); put(112, "12:00:00"); put(128, "Dec 25 2026");
  put(288, loader ? "CAPTLDR" : "CAPTBTN"); put(296, "b43");
  return b.buffer;
}

if (demo) {
  bt = demoBluetooth(new URLSearchParams(location.search).get("demo"));
  const ldr = new URLSearchParams(location.search).get("loader");
  if (ldr !== "only") file = parseImage("demo", demoImage(false));
  if (new URLSearchParams(location.search).has("nofile")) file = null;
  if (new URLSearchParams(location.search).has("clip")) {
    const b = new Uint8Array(16 + 160000), v = new DataView(b.buffer);
    b.set(new TextEncoder().encode("PCM1")); v.setUint32(4, 32000, true); v.setUint32(8, 320000, true); v.setUint32(12, 4, true);
    clip = parseClip("demo.bin", b.buffer);
  }
  if (ldr !== null) ldrFile = parseImage("demo", demoImage(true));
  document.querySelector("h1").textContent += " (demo)";
  say("file-msg", "A made-up file and nodes: nothing real is written.");
}
$("unsupported").hidden = !!bt;
render();
if ("serviceWorker" in navigator && !demo) navigator.serviceWorker.register("sw.js").catch(() => {});
window.addEventListener("beforeunload", e => { if (nodes.some(n => n.running)) e.preventDefault(); });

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
const CTL = { BEGIN: 1, STOP: 2, START_APP: 3 };   // to the loader (loader/src/main.c)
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
};
const WINDOW = 24 * 1024;  // bytes sent past what the loader has written (its buffer is 40 KB)
const STALL_MS = 2000;     // nothing taken for this long: ask where it is and go on from there
// Why the loader started (esp_reset_reason), where that says what ended an app's trial.
const RESET = { 1: "it lost power", 3: "it restarted itself", 4: "it crashed", 5: "it hung", 6: "it hung", 7: "it hung", 9: "its supply dipped (brown-out)", 11: "USB reset it" };
const CONNECT_MS = 15000;    // a connect with no answer by then is given up, and tried again
const BACK_MS = 60000;       // a node that restarted, or whose link went: tried again for this long (the loader waits 3 min)
const CHIP_C6 = 13;

const $ = id => document.getElementById(id);
const demo = new URLSearchParams(location.search).has("demo");
const sleep = ms => new Promise(r => setTimeout(r, ms));
const text = dv => new TextDecoder().decode(dv);
const kb = n => `${Math.round(n / 1024)} KB`;

let bt = navigator.bluetooth;
let file = null;    // { name, bytes, board, version, built }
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
  if (str(OURS, 8) !== "CAPTBTN") {
    throw new Error(str(DESC + 48, 32) === "capture_button"
      ? "This build is from before updates over Bluetooth: it can't be written this way."
      : "This isn't firmware for these buttons. Pick a file from update-files/.");
  }
  return { name, bytes: b, board: str(OURS + 8, 24), version: str(DESC + 16, 32), built: `${str(DESC + 96, 16)} ${str(DESC + 80, 16)}` };
}

$("file").addEventListener("change", async () => {
  const f = $("file").files[0];
  file = null;
  say("file-msg");
  if (f) {
    try { file = parseImage(f.name, await f.arrayBuffer()); } catch (e) { say("file-msg", e.message, "bad"); }
  }
  for (const n of nodes) if (!n.running) n.fresh();
  render();
});
function showFile() {
  $("file-info").replaceChildren(...(file ? [["Board", file.board], ["Version", file.version], ["Built", file.built], ["Size", kb(file.bytes.length)]] : [])
    .flatMap(([k, v]) => ["dt", "dd"].map((t, i) => { const e = document.createElement(t); e.textContent = [k, v][i]; return e; })));
  $("file-info").hidden = !file;
}

// ---- a node ------------------------------------------------------------------------

const LOOK = 0, RESTART = 1, LOADER = 2, WRITE = 3, CHECK = 4, START = 5, CONFIRM = 6, ALL_DONE = 7;
const STEPS = ["Connect", "Restart into the loader", "Connect to the loader", "Write the firmware", "Check it",
               "Start the new firmware", "Connect and confirm the version"];
class Stopped extends Error {}
class NeedPick extends Error {}  // the loader has to be chosen by hand

class Node {
  constructor(device) {
    this.device = device;     // the one chosen (the app's; with a loader that shares its address, the loader's too)
    this.ldr = null;          // the loader's own device, if it has another address
    this.id = null;
    this.name = device.name || "Node";
    this.link = null;         // { device, kind: "app" | "loader", ... } while connected
    this.at = LOOK;           // the step that's next, or going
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
    const info = svc && await svc.getCharacteristic(LDR.info);
    if (info && text(await info.readValue()) !== "app") {  // (the app has the loader's service too, and says so)
      const l = { device, kind: "loader", info, ctl: await svc.getCharacteristic(LDR.ctl), data: await svc.getCharacteristic(LDR.data) };
      l.ctl.addEventListener("characteristicvaluechanged", e => {
        l.status = parseStatus(e.target.value);
        if (this.wake) this.wake();
      });
      await l.ctl.startNotifications();
      await readLoader(l);
      return l;
    }
    const app = await server.getPrimaryService(APP.svc);
    const l = { device, kind: "app", cmd: await app.getCharacteristic(APP.cmd) };
    const fw = text(await (await app.getCharacteristic(APP.fw)).readValue()).split("\n");
    [l.version, l.date, l.time, l.board, l.loader, l.id] = fw;
    l.same = fw[6] === "1";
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

  // --- the steps
  // One step from the one that's next. (The loader does CHECK and START by itself once it has everything, so they're
  // part of WRITE here.)
  async step() {
    switch (this.at) {
    case LOOK: {
      const l = await this.back(this.device, "Connecting…", 20000);
      if (l.kind === "loader") {
        if (!l.same) { this.ldr = this.device; this.device = null; }
        this.at = WRITE;
      } else {
        this.at = RESTART;
      }
      this.say("");
      return;
    }
    case RESTART: {
      const l = this.link?.kind === "app" ? this.link : await this.back(this.device, "Connecting…", 20000);
      if (l.kind === "loader") { this.at = WRITE; return; }
      if (!l.loader || l.loader === "-") throw new Error("This node has no update loader yet. It needs one USB flash of a current build first.");
      this.fits();
      this.say("Restarting into its loader…");
      await l.cmd.writeValueWithResponse(new Uint8Array([OP_LOADER, ...new TextEncoder().encode("LOAD")])).catch(e => {
        if (this.link === l) throw e;  // (one that restarted before answering did what was asked)
      });
      if (!await this.leaves(8000)) throw new Error("It didn't restart. It refuses on a low battery: charge it, or plug in USB, and try again.");
      this.same = l.same;
      this.at = LOADER;
      this.say("It's restarting into its loader.");
      return;
    }
    case LOADER: {
      const device = this.ldr || (this.same ? this.device : null);
      if (!device) throw new NeedPick(`Its loader is an older one, with an address of its own: choose "Update ${this.id || "…"}" too. (A USB flash replaces the loader.)`);
      const l = await this.back(device, "Connecting to its loader…");
      if (l.kind !== "loader") { this.at = RESTART; throw new Error("It came back as its normal firmware, not the loader. Its battery may be low."); }
      this.at = WRITE;
      this.say("");
      return;
    }
    case WRITE: await this.write(); this.at = CONFIRM; return;
    case CONFIRM: {
      if (!this.device) { this.at = ALL_DONE; this.say(`Written and checked: it's starting ${this.sent.version}. (Add it again to see it running.)`, "ok"); return; }
      await sleep(3000);
      const l = await this.back(this.device, "Written and checked. Waiting for it to come back…");
      if (l.kind === "loader") {
        this.at = WRITE;
        throw new Error(`The new firmware didn't start properly${l.why ? `: ${l.why}` : ""}. It's in its loader again.`);
      }
      if (!l.version.startsWith(`git:${this.sent.version} `)) { this.at = RESTART; throw new Error(`It's running ${l.version}, not what was sent.`); }
      this.at = ALL_DONE;
      this.say(`Done: running ${this.sent.version}.`, "ok");
      l.device.gatt.disconnect();  // (its connection is of no more use here)
    }
    }
  }

  fits() {
    if (!file) throw new Error("Choose the firmware file first.");
    if (this.board && this.board !== file.board) throw new Error(`The file is for ${file.board}, and this is a ${this.board}.`);
    if (this.link?.room && file.bytes.length > this.link.room) throw new Error(`The file is larger than the app's ${kb(this.link.room)}.`);
  }
  // It already runs the file's version.
  current() { return !!file && this.link?.kind === "app" && this.link.version.startsWith(`git:${file.version} `); }

  async write() {
    let l = this.link?.kind === "loader" ? this.link : await this.back(this.ldr || this.device, "Connecting to its loader…");
    if (l.kind !== "loader") { this.at = RESTART; throw new Error("It's back in its normal firmware."); }
    this.fits();
    const sent = this.sent = file;
    for (;;) {  // (from the start each time: the loader keeps nothing of a try that was cut off)
      try {
        this.at = WRITE;
        this.part = 0;
        this.say("Starting…");
        await readLoader(l);  // (again: the MTU may have been agreed after connecting)
        await this.send(l, sent.bytes);
        break;
      } catch (e) {
        if (this.link === l || this.stopping) { this.at = WRITE; throw e; }
        if (l.status.written === sent.bytes.length) break;  // (all there: it may have gone to start the app)
        l = await this.back(l.device, "The connection went. Trying to get it back…");
        if (l.kind !== "loader") { this.at = RESTART; throw e; }
      }
    }
    this.at = START;
    this.say("Starting the new firmware…");
    if (!await this.leaves(5000)) this.link?.device.gatt.disconnect();
  }

  // The next status, or null after ms (or when the link goes).
  statusIn(l, ms) {
    return new Promise(done => {
      const t = setTimeout(() => { this.wake = null; done(null); }, ms);
      this.wake = () => { clearTimeout(t); this.wake = null; done(l.status); };
    });
  }

  async send(l, bytes) {
    const dv = new DataView(new ArrayBuffer(5));
    dv.setUint8(0, CTL.BEGIN);
    dv.setUint32(1, bytes.length, true);
    await l.ctl.writeValueWithResponse(dv);
    l.status = parseStatus(await l.ctl.readValue());  // (not the last try's)
    const until = Date.now() + 10000;
    while (l.status.state !== ST.RECEIVING) {
      if (this.link !== l) throw new Error("The connection went.");
      if (l.status.state === ST.FAILED) throw new Error(ERR[l.status.err] || `Error ${l.status.err}.`);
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
      if (s.written !== last) {
        last = s.written;
        moved = Date.now();
        const secs = (moved - t0) / 1000, rate = s.written / Math.max(secs, 0.1);
        this.part = s.written / bytes.length;
        if (s.state === ST.CHECKING) this.at = CHECK;
        this.say(s.state === ST.CHECKING ? "Checking the image…" : `${kb(s.written)} of ${kb(bytes.length)}` +
          (secs > 2 && s.written ? `, ${(rate / 1024).toFixed(0)} KB/s, about ${Math.ceil((bytes.length - s.written) / rate)} s left` : ""));
      }
      if (s.state === ST.RECEIVING && at < bytes.length && at - s.written < WINDOW) {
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

  // Runs one step, or all that are left. auto: added with "as soon as it's added", so one that has this version already
  // is left alone.
  async run(all, auto = false) {
    if (this.running) return;
    this.running = true;
    this.stopping = this.pick = this.failed = false;
    if (this.at === ALL_DONE) this.at = LOOK;
    render();
    wakeLock();
    try {
      do {
        await this.step();
        if (auto && this.at === RESTART && this.current()) {
          this.at = ALL_DONE;
          this.say(`It's already running ${file.version}.`, "ok");
          this.link.device.gatt.disconnect();
        }
        if (all && this.at === RESTART && !file) { this.say("Choose the firmware file, then Update."); break; }
        this.check();
      } while (all && this.at !== ALL_DONE);
    } catch (e) {
      if (e instanceof NeedPick) this.pick = true;
      else if (!(e instanceof Stopped)) this.failed = true;
      this.say(e.message, e instanceof NeedPick ? "warn" : e instanceof Stopped ? "" : "bad");
    }
    this.running = this.stopping = false;
    wakeLock();
    render();
  }

  // Another file: what was done with the last one doesn't count.
  fresh() {
    if (this.at === ALL_DONE) { this.at = LOOK; this.say(""); }
    this.failed = false;
  }

  async startApp() {
    const l = this.link;
    if (this.running || l?.kind !== "loader") return;
    this.running = true;
    render();
    try {
      await l.ctl.writeValueWithResponse(new Uint8Array([CTL.START_APP])).catch(e => { if (this.link === l) throw e; });
      if (await this.leaves(5000)) { this.at = LOOK; this.say("It's starting the firmware it had."); }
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
      <ol class="steps">${STEPS.map((s, i) => `<li title="${i + 1}. ${s}"></li>`).join("")}</ol>
      <div class="what note"></div><div class="msg" role="status"></div>
      <div class="row"><button data-do="all" class="primary">Update</button><button data-do="next"></button>
        <button data-do="pick" class="primary"></button><button data-do="stop">Stop</button>
        <button data-do="app">Leave it as it is, start its firmware</button><button data-do="remove">Remove</button></div>`;
    e.addEventListener("click", ev => {
      const d = ev.target.closest("button")?.dataset.do;
      if (d === "all" || d === "next") { this.whole = d === "all"; this.run(this.whole); }
      else if (d === "pick") this.pickLoader();
      else if (d === "stop") { this.stopping = true; if (this.wake) this.wake(); this.render(); }
      else if (d === "app") this.startApp();
      else if (d === "remove") this.remove();
    });
    $("nodes").append(e);
  }
  render() {
    const q = d => this.el.querySelector(`[data-do=${d}]`), l = this.link, i = this.at, done = i === ALL_DONE;
    this.el.querySelector("b").textContent = this.name;
    this.el.querySelector(".head .note").textContent = [this.board, l?.kind === "loader" ? "in its update loader" : l?.version?.split(" ")[0].replace("git:", ""), l ? "" : "not connected"].filter(Boolean).join(" · ");
    [...this.el.querySelectorAll(".steps li")].forEach((x, k) => {
      x.className = k < i ? "done" : k === i && this.running ? "now" : k === i && this.failed ? "bad" : "";
      x.style.setProperty("--p", `${k === WRITE ? this.part * 100 : 0}%`);
    });
    this.el.querySelector(".what").textContent = done ? "" : `Step ${i + 1} of ${STEPS.length}: ${STEPS[i]}`;
    const m = this.el.querySelector(".msg");
    m.textContent = this.msg; m.className = `msg ${this.cls}`; m.hidden = !this.msg;
    q("all").hidden = this.running || this.pick;
    q("all").textContent = this.failed ? "Try again" : done ? "Update again" : i > RESTART ? "Finish the update" : "Update";
    q("all").disabled = !file;
    q("next").hidden = this.running || this.pick || done;
    q("next").textContent = `Only step ${i + 1}: ${STEPS[i]}`;
    q("next").disabled = i !== LOOK && !file;
    q("pick").hidden = this.running || !this.pick;
    q("pick").textContent = `Choose Update ${this.id || "…"}`;
    q("stop").hidden = !this.running;
    q("stop").disabled = this.stopping || i > WRITE;  // (from there the loader goes on by itself)
    q("app").hidden = this.running || l?.kind !== "loader" || !l.status.appOk;
    q("remove").hidden = this.running;
  }
}

async function readLoader(l) {
  const t = text(await l.info.readValue()).split("\n");
  [l.board, l.id, l.loader, l.version, l.app] = t;
  l.room = +t[5];
  l.mtu = +t[6];
  l.why = RESET[+t[7]];
  l.same = t[8] === "1";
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
  n.fresh();
  n.whole = $("auto").checked;
  n.run(n.whole, true);
};
$("all").onclick = () => { for (const n of waiting()) { n.whole = true; n.run(true, true); } };
const waiting = () => nodes.filter(n => !n.running && !n.pick && n.at !== ALL_DONE);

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
  $("all").disabled = !file;
  $("all").textContent = `Update all ${waiting().length}`;
  for (const n of nodes) n.render();
}

// ---- ?demo: simulated nodes ---------------------------------------------------------------
// At the level of Web Bluetooth's objects, so everything above runs as with real ones. Each Add gives the next of four.
// ?demo=<fault> gives the first one something that goes wrong: lost (chunks go missing), cut (the link goes half way),
// board (it's a XIAO), old (no loader), oldldr (a loader with its own address), crash (the new firmware doesn't start
// properly), low (a low battery).
function demoNode(id, fault) {
  const enc = s => new DataView(new TextEncoder().encode(s).buffer);
  const board = fault === "board" ? "xiao_c6" : "b43", same = fault !== "oldldr";
  let version = "c2507fa078", elf = "1a2b3c4d5e", mode = "app", crashed = false, cuts = fault === "cut" ? 1 : 0, away = 0;
  class Chr extends EventTarget {
    constructor(h) { super(); this.h = h; }
    async readValue() { await sleep(20); return this.h.read(); }
    async writeValueWithResponse(v) { await sleep(20); this.h.write(new Uint8Array(v.buffer || v)); }
    async writeValueWithoutResponse(v) { await sleep(2); this.h.write(v); }
    async startNotifications() { this.h.on = v => { this.value = v; this.dispatchEvent(new Event("characteristicvaluechanged")); }; }
  }
  class Device extends EventTarget {
    constructor(name, modes) {
      super();
      this.name = name;
      const dev = this;
      this.gatt = {
        connected: false,
        async connect() {
          await sleep(300);
          if (!modes.includes(mode) || Date.now() < away) throw new Error("Bluetooth Device is no longer in range.");
          this.connected = true;
          const kind = mode, c = kind === "app" ? appChrs() : ldrChrs(dev);
          return { async getPrimaryService(u) {
            if (u !== (kind === "app" ? APP.svc : LDR.svc) && !same) throw new Error("No Services matching UUID.");
            return { async getCharacteristic(x) { return c[x]; } };
          } };
        },
        disconnect() { if (this.connected) { this.connected = false; dev.dispatchEvent(new Event("gattserverdisconnected")); } },
      };
    }
  }
  const go = (from, to) => setTimeout(() => { mode = to; away = Date.now() + 1500; from.gatt.disconnect(); }, 500);
  const app = new Device(`Button-${id}`, same ? ["app", "loader"] : ["app"]);
  const loader = same ? app : new Device(`Update ${id}`, ["loader"]);
  const appChrs = () => ({
    [APP.fw]: new Chr({ read: () => enc(`git:${version} elf:${elf}\nDec 25 2026\n15:04:05` + (fault === "old" ? "" : `\n${board}\nc2507fa078\n${id}\n${+same}`)) }),
    [APP.cmd]: new Chr({ write: v => { if (v[0] === OP_LOADER && fault !== "low") go(app, "loader"); } }),
    [LDR.info]: new Chr({ read: () => enc("app") }),
  });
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
      } else if (v[0] === CTL.STOP) fail(7);
      else if (v[0] === CTL.START_APP) go(dev, "app");
    } });
    let asked = false;
    return {
      [LDR.info]: new Chr({ read: () => enc([board, id, "c2507fa078", st.appOk ? version : "-", !st.appOk ? "none" : crashed ? "crashed" : "ok", 0x250000, 517, crashed ? 4 : 3, +same].join("\n")) }),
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
function demoImage() {
  const b = new Uint8Array(400000), dv = new DataView(b.buffer), put = (at, s) => b.set(new TextEncoder().encode(s), at);
  b[0] = 0xE9;
  dv.setUint16(12, CHIP_C6, true);
  dv.setUint32(32, 0xABCD5432, true);
  put(48, "0123456789"); put(80, "capture_button"); put(112, "12:00:00"); put(128, "Dec 25 2026");
  put(288, "CAPTBTN"); put(296, "b43");
  return b.buffer;
}

if (demo) {
  bt = demoBluetooth(new URLSearchParams(location.search).get("demo"));
  file = parseImage("demo", demoImage());
  document.querySelector("h1").textContent += " (demo)";
  say("file-msg", "A made-up file and nodes: nothing real is written.");
}
$("unsupported").hidden = !!bt;
render();
if ("serviceWorker" in navigator && !demo) navigator.serviceWorker.register("sw.js").catch(() => {});
window.addEventListener("beforeunload", e => { if (nodes.some(n => n.running)) e.preventDefault(); });

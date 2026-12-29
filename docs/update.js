// Firmware update over BLE (design/update.md in the repository). The button's app is asked to restart into its update
// loader, a small firmware of its own (loader/) that shows up as a new device, "Update <id>"; the loader is given the
// image and starts it. With ?demo, a simulated button (at the end of this file).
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
const RECONNECT_MS = 60000;  // the link lost while writing: tried again for this long (the loader waits 3 min)
const CHIP_C6 = 13;

const $ = id => document.getElementById(id);
const demo = new URLSearchParams(location.search).has("demo");
const sleep = ms => new Promise(r => setTimeout(r, ms));
const text = dv => new TextDecoder().decode(dv);
const kb = n => `${Math.round(n / 1024)} KB`;

let bt = navigator.bluetooth;
let file = null;    // { name, bytes, board, version, elf }
let link = null;    // { device, kind: "app" | "loader", ... }
let appDevice = null;  // the button as its app, to look at again once it's updated
let expect = null;  // the id of the loader to look for, after the app was asked to restart into it
let sending = false;  // the app was asked to restart to be given the file: write it once its loader is connected
let busy = false, stopping = false;

function say(id, msg, cls = "") {
  const e = $(id);
  e.textContent = msg || "";
  e.className = `msg ${cls}`;
  e.hidden = !msg;
}
function facts(id, rows) {
  $(id).replaceChildren(...rows.flatMap(([k, v]) => {
    const t = document.createElement("dt"), d = document.createElement("dd");
    t.textContent = k; d.textContent = v;
    return [t, d];
  }));
  $(id).hidden = !rows.length;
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
  facts("file-info", []);
  if (f) {
    try {
      file = parseImage(f.name, await f.arrayBuffer());
      showFile();
    } catch (e) { say("file-msg", e.message, "bad"); }
  }
  render();
});
function showFile() {
  facts("file-info", [["Board", file.board], ["Version", file.version], ["Built", file.built], ["Size", kb(file.bytes.length)]]);
}

// ---- connecting --------------------------------------------------------------------

async function pick(options) {
  try {
    return await bt.requestDevice(options);
  } catch (e) {
    if (e.name === "NotFoundError") return null;  // (closed without choosing)
    throw e;
  }
}

function onGone(e) {
  if (!link || e.target !== link.device) return;
  const was = link;
  link = null;
  if (was.wake) was.wake();
  if (!busy) say("dev-msg", "Disconnected.");
  render();
}

async function open(device) {
  device.removeEventListener("gattserverdisconnected", onGone);
  device.addEventListener("gattserverdisconnected", onGone);
  const server = await device.gatt.connect();
  let svc = await server.getPrimaryService(LDR.svc).catch(() => null);
  if (svc) {
    const l = { device, kind: "loader", ctl: await svc.getCharacteristic(LDR.ctl), data: await svc.getCharacteristic(LDR.data) };
    l.info = await svc.getCharacteristic(LDR.info);
    l.ctl.addEventListener("characteristicvaluechanged", e => {
      l.status = parseStatus(e.target.value);
      if (l.wake) l.wake();
    });
    await l.ctl.startNotifications();
    await readLoader(l);
    return l;
  }
  svc = await server.getPrimaryService(APP.svc);
  const l = { device, kind: "app", cmd: await svc.getCharacteristic(APP.cmd) };
  const fw = text(await (await svc.getCharacteristic(APP.fw)).readValue()).split("\n");
  [l.version, l.date, l.time, l.board, l.loader, l.id] = fw;
  return l;
}

async function readLoader(l) {
  const t = text(await l.info.readValue()).split("\n");
  [l.board, l.id, l.loader, l.version, l.app] = t;
  l.room = +t[5];
  l.mtu = +t[6];
  l.why = RESET[+t[7]];
  l.status = parseStatus(await l.ctl.readValue());
}

function parseStatus(dv) {
  return { state: dv.getUint8(0), err: dv.getUint8(1), resend: dv.getUint8(2), appOk: !!dv.getUint8(3),
           size: dv.getUint32(4, true), next: dv.getUint32(8, true), written: dv.getUint32(12, true) };
}

async function connect(options) {
  if (busy) return;
  busy = true;
  render();
  try {
    const device = await pick(options);
    if (device) {
      if (link) { const old = link.device; link = null; old.gatt.disconnect(); }
      say("up-msg");
      say("dev-msg", "Connecting…");
      try {
        link = await open(device);
      } catch (e) {
        device.gatt.disconnect();
        throw e;
      }
      if (link.kind === "app") { appDevice = device; expect = null; sending = false; }
      else if (expect !== link.id) { appDevice = null; expect = link.id; sending = false; }  // (another button's loader)
      say("dev-msg");
    }
  } catch (e) {
    say("dev-msg", `Couldn't connect: ${e.message}`, "bad");
  }
  busy = false;
  render();
  if (sending && link?.kind === "loader" && !$("write").disabled) write();
}

const BOTH = [APP.svc, LDR.svc];
$("connect").onclick = () => connect({ filters: BOTH.map(s => ({ services: [s] })), optionalServices: BOTH });
$("connect-loader").onclick = () => connect({ filters: [{ name: `Update ${expect}` }], optionalServices: BOTH });
$("disconnect").onclick = () => { if (link) link.device.gatt.disconnect(); };

// ---- into the loader ------------------------------------------------------------------

$("to-loader").onclick = async () => {
  if (busy || !link || link.kind !== "app") return;
  busy = true;
  render();
  const l = link;
  say("dev-msg", "Restarting into the loader…");
  try {
    await l.cmd.writeValueWithResponse(new Uint8Array([OP_LOADER, ...new TextEncoder().encode("LOAD")])).catch(e => {
      if (link === l) throw e;  // (one that restarted before answering did what was asked)
    });
    for (let i = 0; i < 80 && link === l; i++) await sleep(100);
    if (link === l) {
      say("dev-msg", "It didn't restart. It refuses on a low battery: charge it, or plug in USB, and try again.", "bad");
    } else {
      expect = l.id || null;
      sending = true;
      say("dev-msg", expect ? `Connect to "Update ${expect}" and the file is written.` : 'It\'s now in the list as "Update …": connect to that.', "ok");
    }
  } catch (e) {
    say("dev-msg", `That didn't work: ${e.message}`, "bad");
  }
  busy = false;
  render();
};

$("start-app").onclick = async () => {
  if (busy || !link || link.kind !== "loader") return;
  busy = true;
  render();
  const l = link;
  try {
    await l.ctl.writeValueWithResponse(new Uint8Array([CTL.START_APP])).catch(e => { if (link === l) throw e; });
    for (let i = 0; i < 50 && link === l; i++) await sleep(100);
    if (link === l) say("dev-msg", "It didn't start: the app may be broken. Write the firmware.", "bad");
    else { expect = null; say("dev-msg", "It's starting the app it had.", "ok"); }
  } catch (e) { say("dev-msg", `That didn't work: ${e.message}`, "bad"); }
  busy = false;
  render();
};

// ---- the update -----------------------------------------------------------------------

// The next status, or null after ms (or when the link goes).
function statusIn(l, ms) {
  return new Promise(done => {
    const t = setTimeout(() => { l.wake = null; done(null); }, ms);
    l.wake = () => { clearTimeout(t); l.wake = null; done(l.status); };
  });
}

async function send(l, bytes) {
  const dv = new DataView(new ArrayBuffer(5));
  dv.setUint8(0, CTL.BEGIN);
  dv.setUint32(1, bytes.length, true);
  await l.ctl.writeValueWithResponse(dv);
  l.status = parseStatus(await l.ctl.readValue());  // (not the last try's)
  const until = Date.now() + 10000;
  while (l.status.state !== ST.RECEIVING) {
    if (link !== l) throw new Error("The connection went.");
    if (l.status.state === ST.FAILED) throw new Error(ERR[l.status.err] || `Error ${l.status.err}.`);
    if (Date.now() > until) throw new Error("The loader didn't answer.");
    if (!await statusIn(l, 500) && link === l) l.status = parseStatus(await l.ctl.readValue());
  }
  const chunk = Math.min(512, l.mtu - 3) - 4, t0 = Date.now();
  const buf = new Uint8Array(4 + chunk), head = new DataView(buf.buffer);
  let at = 0, resend = l.status.resend, moved = Date.now(), last = -1, fails = 0;
  for (;;) {
    const s = l.status;
    if (link !== l) throw new Error("The connection went.");
    if (s.state === ST.DONE) return;
    if (s.state === ST.FAILED) throw new Error(ERR[s.err] || `Error ${s.err}.`);
    if (stopping) {
      await l.ctl.writeValueWithResponse(new Uint8Array([CTL.STOP]));
      stopping = false;
      while (link === l && l.status.state === ST.RECEIVING) await statusIn(l, 500);
      continue;
    }
    if (s.resend !== resend) { resend = s.resend; at = s.next; }
    if (s.written !== last) {
      last = s.written;
      moved = Date.now();
      const secs = (moved - t0) / 1000, rate = s.written / Math.max(secs, 0.1);
      $("bar").value = s.written / bytes.length;
      say("up-msg", s.state === ST.CHECKING ? "Checking the image…"
        : `${kb(s.written)} of ${kb(bytes.length)}` + (secs > 2 && rate ? `, about ${Math.ceil((bytes.length - s.written) / rate)} s left` : ""));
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
        if (link === l && ++fails > 50) throw e;
        await sleep(20);
      }
      continue;
    }
    await statusIn(l, STALL_MS);
    if (link === l && l.status.state === ST.RECEIVING && Date.now() - moved > STALL_MS) {
      l.status = parseStatus(await l.ctl.readValue());
      at = l.status.next;
      resend = l.status.resend;
      moved = Date.now();
    }
  }
}

// The loader again after the link went: the same device, so no choosing. Null if it doesn't come back in time.
async function reconnect(device) {
  for (const until = Date.now() + RECONNECT_MS; Date.now() < until && !stopping;) {
    say("up-msg", "The connection went. Trying to get it back…", "warn");
    await sleep(2000);
    try {
      const l = await Promise.race([open(device), sleep(15000).then(() => { throw new Error("no answer"); })]);
      if (l.kind === "loader") return l;
      device.gatt.disconnect();
      return null;
    } catch { device.gatt.disconnect(); }
  }
  return null;
}

// The button as its app again, running what was sent.
async function verify(sent) {
  if (!appDevice) {
    say("up-msg", "Written and checked. The button is starting it; connect to see it running.", "ok");
    return;
  }
  const device = appDevice;
  for (let i = 0; i < 6; i++) {
    say("up-msg", "Written and checked. Waiting for the button to come back…");
    await sleep(4000);
    try {
      const l = await Promise.race([open(device), sleep(10000).then(() => { throw new Error("no answer"); })]);
      link = l;
      expect = null;
      if (l.version.startsWith(`git:${sent.version} `)) say("up-msg", `Done: running ${sent.version}.`, "ok");
      else say("up-msg", `The button is running ${l.version}, not what was sent.`, "bad");
      return;
    } catch { device.gatt.disconnect(); }
  }
  say("up-msg", `Written and checked, but the button hasn't come back yet. If it shows up as "Update ${expect || "…"}", the new firmware didn't start properly.`, "warn");
}

async function write() {
  if (busy || !file || !link || link.kind !== "loader") return;
  busy = true;
  sending = false;
  stopping = false;
  render();
  const sent = file;
  let l = link, lock = null;
  $("bar").value = 0;
  $("bar").hidden = false;
  $("stop").hidden = false;
  say("up-msg", "Starting…");
  try {
    lock = await navigator.wakeLock?.request("screen").catch(() => null);
    for (;;) {  // (from the start each time: the loader keeps nothing of a try that was cut off)
      try {
        await readLoader(l);  // (again: the MTU may have been agreed after connecting)
        await send(l, sent.bytes);
        break;
      } catch (e) {
        if (link === l || stopping) throw e;
        if (l.status.written === sent.bytes.length) break;  // (all there: it may have gone to start the app)
        const again = await reconnect(l.device);
        if (!again) throw e;
        l = link = again;
        render();
      }
    }
    $("stop").hidden = true;
    for (let i = 0; i < 30 && link === l; i++) await sleep(100);
    await verify(sent);
  } catch (e) {
    say("up-msg", `Not updated. ${e.message}`, "bad");
    if (link === l) await readLoader(l).catch(() => {});
  }
  lock?.release().catch(() => {});
  $("stop").hidden = true;
  busy = false;
  render();
}
$("write").onclick = write;
$("stop").onclick = () => { stopping = true; };

// ---- what shows ------------------------------------------------------------------------

function render() {
  const l = link, loader = l?.kind === "loader";
  const wrong = l && file && l.board && l.board !== file.board;
  const canLoad = l?.kind === "app" && l.loader && l.loader !== "-";
  $("connect").hidden = !!l;
  $("connect").classList.toggle("primary", !expect);
  $("connect-loader").hidden = !!l || !expect;
  $("connect-loader").textContent = `Connect to Update ${expect}`;
  $("disconnect").hidden = !l;
  $("to-loader").hidden = !canLoad;
  $("start-app").hidden = !loader || !l.status.appOk;
  for (const id of ["connect", "connect-loader", "disconnect", "start-app"]) $(id).disabled = busy || !bt;
  $("to-loader").disabled = busy || !file || wrong;
  $("write").disabled = busy || !loader || !file || wrong || file.bytes.length > l.room;
  if (!l) facts("dev-info", []);
  else if (loader) {
    facts("dev-info", [["Button", `${l.id}, in its update loader`], ["Board", l.board], ["Loader", l.loader],
      ["App", !l.status.appOk ? "none: it needs one written" : l.app === "crashed" ? `${l.version}, which reset before it had run for 10 s${l.why ? `: ${l.why}` : ""}` : l.version]]);
  } else {
    facts("dev-info", [["Button", l.device.name || "?"], ["Board", l.board || "not said"], ["Firmware", l.version],
      ["Built", `${l.date} ${l.time}`], ["Loader", canLoad ? l.loader : "none"]]);
  }
  if (busy || !l) return say("dev-hint");
  if (wrong) say("dev-hint", `The file is for ${file.board}, and this is a ${l.board}.`, "bad");
  else if (l.kind === "app" && !canLoad) say("dev-hint", "This button has no update loader yet. It needs one USB flash of a current build first.", "bad");
  else if (loader && file && file.bytes.length > l.room) say("dev-hint", `The file is larger than the app's ${kb(l.room)}.`, "bad");
  else if (!file) say("dev-hint", "Pick the firmware file first.");
  else if (l.kind === "app" && l.version?.startsWith(`git:${file.version} `) && !$("up-msg").classList.contains("ok")) say("dev-hint", "It's already running this version.", "warn");
  else say("dev-hint");
}

// ---- ?demo: a simulated button ------------------------------------------------------------
// At the level of Web Bluetooth's objects, so everything above runs as with a real one. ?demo=<fault> tries what can
// go wrong: lost (chunks go missing), cut (the link goes half way), board (it's a XIAO), old (no loader), crash (the
// new firmware doesn't start properly), low (a low battery).
function demoBluetooth(fault) {
  const enc = s => new DataView(new TextEncoder().encode(s).buffer);
  const board = fault === "board" ? "xiao_c6" : "b43";
  let version = "c2507fa078", elf = "1a2b3c4d5e", mode = "app", crashed = false, cuts = fault === "cut" ? 1 : 0;
  class Chr extends EventTarget {
    constructor(h) { super(); this.h = h; }
    async readValue() { await sleep(20); return this.h.read(); }
    async writeValueWithResponse(v) { await sleep(20); this.h.write(new Uint8Array(v.buffer || v)); }
    async writeValueWithoutResponse(v) { await sleep(2); this.h.write(v); }
    async startNotifications() { this.h.on = v => { this.value = v; this.dispatchEvent(new Event("characteristicvaluechanged")); }; }
  }
  class Device extends EventTarget {
    constructor(name, kind, chrs) {
      super();
      this.name = name;
      const dev = this;
      this.gatt = {
        connected: false,
        async connect() {
          await sleep(300);
          if (mode !== kind) throw new Error("Bluetooth Device is no longer in range.");
          this.connected = true;
          return { async getPrimaryService(u) {
            if (u !== (kind === "app" ? APP.svc : LDR.svc)) throw new Error("No Services matching UUID.");
            const c = chrs();
            return { async getCharacteristic(x) { return c[x]; } };
          } };
        },
        disconnect() { if (this.connected) { this.connected = false; dev.dispatchEvent(new Event("gattserverdisconnected")); } },
      };
    }
  }
  const go = (from, to) => setTimeout(() => { mode = to; from.gatt.disconnect(); }, 500);
  const app = new Device("Button 059A", "app", () => ({
    [APP.fw]: new Chr({ read: () => enc(`git:${version} elf:${elf}\nDec 25 2026\n15:04:05` + (fault === "old" ? "" : `\n${board}\nc2507fa078\n059A`)) }),
    [APP.cmd]: new Chr({ write: v => { if (v[0] === OP_LOADER && fault !== "low") go(app, "loader"); } }),
  }));
  let st, img, rx;
  const reset = () => { st = { state: ST.IDLE, err: 0, resend: 0, appOk: true, size: 0, next: 0, written: 0 }; };
  reset();
  const bytes = () => {
    const d = new DataView(new ArrayBuffer(16));
    [st.state, st.err, st.resend, +st.appOk].forEach((x, i) => d.setUint8(i, x));
    [st.size, st.next, st.written].forEach((x, i) => d.setUint32(4 + 4 * i, x, true));
    return d;
  };
  const loader = new Device("Update 059A", "loader", () => {
    const tell = () => { if (loader.gatt.connected && ctl.h.on) ctl.h.on(bytes()); };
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
        await sleep(12);
        st.written += want;
        if (cuts && st.written > st.size / 2) { cuts--; st.state = ST.FAILED; st.err = 7; loader.gatt.disconnect(); return; }
        if (st.written === st.size) st.state = ST.CHECKING;
        tell();
      }
      if (st.state !== ST.CHECKING) return;
      await sleep(400);
      st.state = ST.DONE; st.appOk = true;
      tell();
      const p = parseImage("", img.buffer);
      if (fault === "crash") { crashed = true; version = p.version; mode = "loader"; setTimeout(() => loader.gatt.disconnect(), 500); }
      else { version = p.version; go(loader, "app"); }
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
      else if (v[0] === CTL.START_APP) go(loader, "app");
    } });
    let asked = false;
    return {
      [LDR.info]: new Chr({ read: () => enc([board, "059A", "c2507fa078", st.appOk ? version : "-", !st.appOk ? "none" : crashed ? "crashed" : "ok", 0x250000, 517].join("\n")) }),
      [LDR.ctl]: ctl,
      [LDR.data]: new Chr({ write: v => {
        const off = new DataView(v.buffer).getUint32(0, true);
        if (st.state !== ST.RECEIVING || (fault === "lost" && Math.random() < 0.01)) return;
        if (off === st.next) { img.set(v.subarray(4), off); st.next += v.length - 4; asked = false; }
        else if (!asked) { asked = true; st.resend++; tell(); }
      } }),
    };
  });
  return { async requestDevice() { await sleep(200); return mode === "app" ? app : loader; } };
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
  showFile();
  say("file-msg", "A made-up file and button: nothing real is written.");
}
$("unsupported").hidden = !!bt;
render();
if ("serviceWorker" in navigator && !demo) navigator.serviceWorker.register("sw.js").catch(() => {});
window.addEventListener("beforeunload", e => { if (busy) e.preventDefault(); });

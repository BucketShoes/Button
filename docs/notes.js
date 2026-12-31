// Notes: free text at a moment, added with the button by the clock. Kept in this browser (localStorage), marked on the
// timeline, saved with its Export and with the recording (slog.js), and read back in with Import.
// A note: { id, t: when it was added (Date.now()), u: last changed, net: network ms then (null: not known), text }.
"use strict";
const notes = (() => {
  const KEY = new URLSearchParams(location.search).has("demo") ? "notes-demo" : "notes";
  let all = [];
  try { all = JSON.parse(localStorage.getItem(KEY) || "[]"); } catch {}
  const dlg = document.getElementById("notes"), list = dlg.querySelector(".nt-list"), input = dlg.querySelector(".nt-new");
  let typed = 0, editing = null;  // when the new one was begun; the one open for editing

  function save() {
    all.sort((a, b) => a.t - b.t);
    try { localStorage.setItem(KEY, JSON.stringify(all)); } catch (e) { alert(`The note couldn't be kept: ${e.message}`); }
    render();
    if (window.tlView) tlView.render();
  }
  const when = t => {
    const d = new Date(t), today = d.toDateString() === new Date().toDateString();
    return (today ? "" : d.toLocaleDateString([], { weekday: "short", day: "numeric", month: "short" }) + " ") + d.toLocaleTimeString();
  };
  function add(text, t) {
    text = text.trim();
    if (!text) return;
    const now = Date.now(), net0 = net.now64();
    all.push({ id: `${now.toString(36)}-${Math.floor(Math.random() * 1e6).toString(36)}`, t, u: now, net: net0 === null ? null : Math.round(net0 - (now - t)), text });
    save();
  }
  function render() {
    document.getElementById("notes-b").classList.toggle("has", all.length > 0);
    if (!dlg.open) return;
    dlg.querySelector(".nt-clear").disabled = !all.length;
    list.replaceChildren(...[...all].reverse().map(n => {
      const e = document.createElement("div");
      if (n.id !== editing) {
        e.className = "nt";
        const b = document.createElement("button"), t = document.createElement("span"), x = document.createElement("span");
        t.className = "tl-t"; t.textContent = when(n.t);
        x.className = "nt-x"; x.textContent = n.text;
        b.append(t, x);
        b.onclick = () => { editing = n.id; render(); };
        e.append(b);
        return e;
      }
      e.className = "nt open";
      const a = document.createElement("textarea"), s = document.createElement("div"), r = document.createElement("div");
      a.value = n.text; a.rows = Math.min(8, n.text.split("\n").length + 1);
      s.className = "note"; s.textContent = `Added ${when(n.t)}${n.u - n.t > 60000 ? `, changed ${when(n.u)}` : ""}`;
      r.className = "row";
      const btn = (name, cls, fn) => { const b = document.createElement("button"); b.textContent = name; b.className = cls; b.onclick = fn; r.append(b); };
      btn("Save", "primary", () => {
        const v = a.value.trim();
        if (!v) return alert("It's empty: Delete removes it.");
        if (v !== n.text) { n.text = v; n.u = Date.now(); }
        editing = null;
        save();
      });
      btn("Cancel", "", () => { editing = null; render(); });
      btn("Delete", "danger", () => { if (confirm("Delete this note?")) { all = all.filter(x => x !== n); editing = null; save(); } });
      e.append(s, a, r);
      setTimeout(() => { e.scrollIntoView({ block: "nearest" }); a.focus(); });
      return e;
    }));
    if (!all.length) list.innerHTML = '<p class="note">None yet.</p>';
  }
  // id: that one open for editing.
  function open(id = null) {
    editing = id;
    if (!dlg.open) dlg.showModal();
    render();
    if (!id) input.focus();
  }
  input.addEventListener("input", () => { if (!input.value) typed = 0; else if (!typed) typed = Date.now(); });
  dlg.querySelector("form").addEventListener("submit", e => {
    e.preventDefault();
    add(input.value, typed || Date.now());
    input.value = "";
    typed = 0;
  });
  dlg.querySelector(".nt-clear").addEventListener("click", () => {
    if (!all.length || !confirm(`Delete all ${all.length} note${all.length === 1 ? "" : "s"} from this browser? The timeline's Export and Save recording keep a copy, if you've used them.`)) return;
    all = []; editing = null;
    save();
  });
  dlg.querySelector(".nt-close").addEventListener("click", () => dlg.close());
  dlg.addEventListener("click", e => { if (e.target === dlg) dlg.close(); });  // (outside it)
  document.getElementById("notes-b").addEventListener("click", () => open());
  // Another copy's notes (an import): the later version of each. How many were new or changed.
  function merge(theirs) {
    let n = 0;
    for (const x of Array.isArray(theirs) ? theirs : []) {
      if (!x || typeof x.text !== "string" || !Number.isFinite(x.t) || !x.id) continue;
      const mine = all.find(y => y.id === x.id), c = { id: String(x.id), t: x.t, u: +x.u || x.t, net: Number.isFinite(x.net) ? x.net : null, text: x.text };
      if (mine && mine.u >= c.u) continue;
      if (mine) Object.assign(mine, c); else all.push(c);
      n++;
    }
    if (n) save();
    return n;
  }
  render();
  return { list: () => all, open, merge };
})();

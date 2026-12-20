# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

ESP32-C6 firmware in C on ESP-IDF 5.5.1 (PlatformIO, not Arduino), a Web Bluetooth control page in `docs/`, a KiCad
board and a case. `README.md` and `INDEX.md` say where things are. The code comments and `design/` carry the reasons
things are as they are: read the doc and the comment block above the code before changing an area.

## Mistakes to avoid

- **Status statements in docs are often old** ("not tested yet", "not built", anything from November 2026, before the
  firmware existed). They are not evidence. Check the code, logs and dumps, then say what they show, or that you don't
  know. Don't write new "not tested yet" notes.
- **Some things are workarounds, not features.** "Power rails held on" (PWR_EN) is a temporary workaround for an
  intermittent inrush glitch, worse when the radio draws more at once (`design/plans.md`, "Power: still open").
  "Stay awake while on" is a workaround for a light-sleep hang. Say so when touching or describing them.
- **A brown-out reset is unexplained until the logs show its cause.** Don't tie new ones to the 2026-12-01 start-up
  fault (inrush, on hardware states that no longer apply).
- **Power behaviour:** say which choice (on, off, shipping), which battery level, and "in the current code"; the design
  is expected to change. Overdischarge is the last protection (there is no protection IC) and must not be loosened;
  low and dead behave differently from normal too. Before adding anything periodic, read the rules in
  `design/power-lifecycle.md` (the paragraph before "USB betrayal").
- **A saved or logged field never changes meaning.** "Change the default" means `config_defaults()` only: saved
  settings, timeline SETTINGS events and page copies record what a button had.
- **Never open, flash or erase a port you picked yourself**, even as a dry run: find a button's port by USB serial
  number. Watchers may already hold the ports (`tools/bench/README.md`, "Not in the repo"). Ask before attaching
  JTAG/GDB (it resets the button), and don't break a USB port on purpose to test recovery.
- **Dump before flashing or pressing Defaults:** both clear the diagnostics (`tools/bench/dumpall.py`).
- **Other IDF or platform versions:** only in a separate worktree with its own `PLATFORMIO_CORE_DIR`; installing a
  platform into `~/.platformio` once broke `pio`. 5.5.1 is deliberate (5.5.6 had problems:
  `design/notes/stability-2026-12-10.md`). Run `pio` from PowerShell.

## The control page

The user sees the system through the page and thinks of features by where they sit on it, so use its names for
things. It may be restructured, so refer to controls by name and function, not position. Run it with `?demo` (five
simulated buttons, about a day of fake history): it is the only way to exercise page changes without a button.
`.claude/launch.json` hardcodes port 8765 but the preview tool may remap the port it opens, so open
`http://127.0.0.1:8765/?demo` directly. The ⓘ help texts and tooltips say what each control does.

Controls whose effect isn't obvious from the label:
- **Defaults** (also BOOT held 8 s): default settings, out of any line, game reset, diagnostics cleared.
- **Reboot** starts the game fresh, after first dropping off the USB bus for 3 s so a PC that gave up on the port
  enumerates it again. **Power off** drops the button out of the network (the others keep its last state).
- Save layout, Free all, Round marks, Clear and the tracker levels are browser-only and never reach a button.
  Everything else the page does to a button is an admin event, logged in every button's timeline.

## Repo rules

- Never commit the Windows username or absolute user paths; use relative paths or `%USERPROFILE%`.
- Git tags are kept. `design/notes/` entries are kept as found.
- `docs/` is the published website (GitHub Pages): only website files go there. The deployed branch is the user's
  setting, not necessarily `main`.

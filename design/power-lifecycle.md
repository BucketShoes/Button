# Power lifecycle and battery levels

Notes on how the button moves between power states, what each state keeps running, and what is still planned. The code is the power section of `src/main.c`.

## The two things it tracks

- **The power choice** (`intent_t`, saved in NVS as `pwr`): on, off or shipping. Only a press, a hold or a page command changes it. Any reset comes back to it; so does the end of a peek. A new firmware image comes up on once, so a flash shows the startup test.
- **What it's doing** (`pwr_t`, the state byte's `power`): on, auto-off, peek or off, plus the deep sleeps. Auto-off and the battery's deep sleeps don't change the choice. A peek from shipping is still "shipping" until it reaches on.

## States

| State | Peripherals | Radio | Game | Leaves by |
|---|---|---|---|---|
| On | powered | full: network, Coded, phones | runs | idle → auto-off; lid 17 s / BOOT 3 s / page → off; dead battery → dead sleep |
| Auto-off | dark; ring and displays 1.5 s every 20 s (won: the ring blinks on-off-on-off-on; battery read then) | as on | runs | any press (it counts as a game press: a hold captures) or any command → on (no startup test); countdown at 5:05 or a win → on; idle (setting) → off, not while a countdown runs; dead battery → dead sleep |
| Peek | powered: from the lid, "LEt gO" and the taps (below); from the page or USB, the battery for 6 s | as on | as it was | the taps in time → on; from the page or USB, 3 presses or a 3 s hold → on; otherwise back to off / shipping / low sleep |
| Off | dark | legacy adverts every 2–2.5 s, phones only | switched off by someone: clocks paused (teams owner stays); after an idle time: they run on, a win without the alarm | lid held 3 s → peek; page → on; low battery or 8 days → low sleep |
| Shipping (deep) | off | none | saved | lid held 7 s, then "LEt gO" and 3 taps → on (below); USB appearing → peek → shipping again; USB going → sleeps again |
| Low (deep) | off | none | saved | lid held 3 s → peek ("LEt gO", 3 taps → on); USB → peek → off; timer every 6 h; PWR_EN held while on USB |
| Dead (deep) | off | none | saved, clocks run on the LP timer | lid → "bAtt Lo" (no sound) → sleeps again; never peeks or turns on (once a wake reading is back above dead, a 3 s hold peeks as from low); a reading at every wake: hourly, every minute on USB; up to low → low sleep; ten rest readings in a row below 3.15 V (each ≥ 10 s after the last counted, the last ≥ 10 min after the first; any rest reading counts) → overdischarge (one at or above 3.15 V clears the count, nothing else does); PWR_EN held while on USB |
| Overdischarge (deep) | off | none | saved, clocks stop | PWR_EN never on, no reading of the cell. No USB: USB appearing only. USB: a timer only (1 or 15 min), then VSYS with PWR_EN off (the charger's output): ≥ 3.9 V → dead, first reading 15 s later; ≥ 3.7 V → again in 1 min; else 15 min. USB gone after a USB wake → 15 min timer only |

Every deep sleep writes the game to RTC RAM and to flash. RTC RAM and the LP timer survive deep sleep and every reset but a power-on, so the clocks advance by the time away. After a power-on (the cell swapped) the flash copy comes back with the clocks paused. The flash copy is cleared whenever it's on or auto-off again, so a later power-on never brings back a stale game.

## Battery levels

The estimate (`s_batt_mv`) is an estimate of the cell's open-circuit voltage, held as a peak of the readings. While charging, the terminal sits above the OCV, so it reads high then; discharging, it's the nearest thing to the OCV there is.

- A rest reading (VSYS powered for 50 ms with nothing else on) is taken as it is.
- A loaded reading above the estimate pushes it up at once. The moment a load lets go (between a sound's notes, say) is the reading nearest the OCV.
- A loaded reading below pulls it down by at most 30 mV a minute: within that of the highest reading of the last minute or so, which a moment with the LEDs, speaker and radio all quiet keeps near the OCV, while a real fall (a dying or cooling cell, 3.7 to 3.3 V) shows within about 15 minutes. (It was 3 mV a minute at first, which suits a large cell but lags a small or cold one.)
- **Fast fall, for small cells:** when the one-minute loaded average is more than 150 mV below the estimate, it falls at up to 100 mV a minute, but never to less than 150 mV above the average. A 200 mAh cell at 200 mA falls about 20 mV a minute on average, and 100 or more at the knee below 3.6 V. The average sits below the OCV by the load's droop. So while that droop (a loud sound included) is under 150 mV, the fast fall can't take the estimate below the OCV: a fanfare can start it, but it stops at the OCV.

A failed read (every conversion an error: SENSE_ERR) is no reading and is ignored. A VSYS reading below 2.5 V (the chip runs from the cell) rebuilds the ADC and reads again, and the second reading is believed: the firmware is the overdischarge protection. (A read that failed outright came back as −2 mV: overdischarge, and while off that went straight to a deep sleep only USB wakes, with the awake LED left lit.) While off, overdischarge needs two readings a minute apart, like the other levels. The awake LED is turned off before every deep sleep: IO23 keeps its level.

A one-minute average of loaded readings below 3.0 V also counts as dead, because the estimate can lag a fast fall and the brown-out detector watches the loaded rail. Readings on USB count too (with PWR_EN on VSYS is the cell, a little high while charging), and the levels apply on USB as on battery: a USB pin reading high isn't proof of charging. The estimate starts again when USB comes or goes. Dead and overdischarge never start BLE or play a sound.

The levels have 50 mV of hysteresis upwards (BATT_HYST_MV): a worse level applies at once, a better one only 50 mV above its threshold. Without it a cell sitting at 3.5 V crossed "low" both ways every minute or two, because the estimate jumps up on any loaded reading above it and falls back. (That flicker was seen while the fall limit was really 3 V a minute, fixed in 2872c4e.)

A deep-sleep wake that isn't a lid press or USB present (the battery check, the VBUS pin with no USB, anything unexpected) reads the cell and goes straight back to sleep before BLE, the speaker or the LEDs are started. BLE only starts once the button is on, in auto-off or off, never for a peek: a peek from shipping or a low-battery sleep that goes back to sleep never advertises. Before every deep sleep the NimBLE host and the controller are stopped and freed, and every LP pad is set and held: the lid switches with the LP pull-up when they're a wake source and isolated otherwise (overdischarge), the pedals, VSYS sense and PWR_EN isolated, VBUS sense an input with no pulls (its divider sets it; it never gets an internal pull, awake or asleep, since that would move the reading). Every start goes in a wake log in RTC RAM (the last 20: cause, pins, the sleep it was in, what it did, battery, time awake), read from the page's Advanced over a direct link. Each wake is counted in RTC RAM with its cause (since the last restart) and shown in the page's Advanced, to find what was waking a near-empty button over and over (2026-11-23: it advertised but couldn't be connected to, with the awake LED pulsing about twice a second; the wakes then each started BLE before going back).

| Level | Range | On | Off |
|---|---|---|---|
| Normal | ≥ 3.5 V | as usual | BLE (legacy, slow) |
| Low | < 3.5 V | as usual, battery flash + beep every 30 s (not within 10 s of another sound), auto-off after 11 min idle at most | no BLE (low sleep) |
| Dead | < 3.3 V (0 %) | goes dark at once into the dead sleep; won't turn on | low sleep; a press shows "bAtt Lo" |
| Overdischarge | < 3.15 V, ten readings in a row over ≥ 10 min | cut-out: deep sleep, USB only | the same |

The cell is unprotected, so the cut-out is the firmware's job. Overdischarge ignores the lid and, on USB, VBUS (a supply that reads high but can't charge mustn't keep waking it), so a false entry leaves an unresponsive button. So a reading below the cut-out is only dead (which still wakes on a press or USB), and it goes on into overdischarge after ten rest readings in a row below 3.15 V, at least 10 s apart and spread over at least 10 min. Every rest reading counts, whatever woke it, so the number of wakes matters, not clock time: dead and overdischarge draw the same in deep sleep, and checking more often would only spend the cell faster. On a shelf that's about ten hourly checks; on USB about ten minutely ones; someone pressing it gets there sooner, and a bad cell connection gets wiggled. Only a reading at or above 3.15 V ends the run (the count is in RTC RAM and in flash, so a reset or a reconnected cell doesn't). The threshold was 3.1 V when one reading was enough.

**Before changing anything periodic (a write, a wake, a reading, a log entry), check it at each level.** Normal and low are within the flash's rating. Dead: a single write at the transition is fine (the highest the voltage will be while dead), but beyond that is risky, so for now no regular writes (dead readings might be kept in RTC RAM some time, not decided). Overdischarge never writes a status, a snapshot or any log (one write on the way back to dead maybe, not thought through yet), never raises PWR_EN, and its readings are guesses; its logic is specific and fragile, and a change that reaches it indirectly counts (the off rest readings feed `over_note`). Don't make overdischarge easier or harder to recover from; only harder to enter by accident.

USB betrayal: VBUS can read digitally high from a supply too weak to charge the cell through the body diode. If that could wake overdischarge, each wake would cost a start's energy and put nothing back, so with USB present overdischarge wakes on its timer only, and ignores USB.

Deep sleep with everything off plus the LDO should be well under 30 µA, comparable to self-discharge. The RTC slow clock and RTC RAM keep running in every deep sleep (they can't be stopped on the C6); the overdischarge sleep just has no timer armed.

The brown-out detector stays at the IDF default (2.51 V on the 3.3 V rail). It's only a backstop for sag under load. A brown-out reset doesn't save power over deep sleep (the chip keeps restarting as the rail recovers), so a high level would just turn load dips into reboot loops.

**Turning on by the lid** (from off, low and shipping, `ASK_*` in `src/main.c`): held long enough (3 s; shipping 7 s), it says "LEt gO" until it's let go, then "tAP" 3, 2, 1. At most 2 s to let go, 3 s from there for the three taps, and 4 s in all (shipping, `SHIP_*`: 2 s, 2.5 s and 3 s). Out of time it's dark, and stays so until a new hold, also with the lid still held. Off and low are asked in a peek by the main loop (`s_ask`), shipping before it starts (`ship_handshake`).

**Turning on from shipping** (`ship_t`, `ship_wake`, `ship_handshake` in `src/main.c`): deep sleep between the steps, which are kept in RTC RAM.

- A press wakes it once for the battery reading (as ever, so a cell that has drifted low still goes on to the dead sleep), then it sleeps again until the lid opens or the 7 s are up. The closed switches wake it on opening, the open ones not at all.
- Let go early: only the timer wakes it, 7 s after that press. So whatever the lid does, it's a few short starts every 7 s (simulated, when it was 5 s: awake about 9 % of the time for a weight tapping on it, 10 % for one rattling on all three switches).
- 7 s held: the only full start, for "LEt gO" and the taps. Not let go within 2 s: dark, and the next wake is the lid opening.
- The in-between wakes end before the settings and logs are loaded, and aren't in the wake log (they're counted). The one with the reading takes about as long as a battery check (335 ms awake after the boot loader in the logs).
- The low and dead sleeps also wake on opening for a switch that's still closed after their 7 s wait, so a held lid doesn't wake them over and over: it takes a release before the next press. (In the dead sleep that opening is one more wake with a reading, and shows nothing.)

**Off (light sleep), the lid held:** no polling. The press arms the closed switches to wake it on opening, and it sleeps until that or until the hold reaches 3 s (the peek). Open, it looks again after 50 ms (bounce). Held on after the peek, only the opening wakes it.

Shipping has no timer except during those steps: only a press or USB wakes it. That's the same as the overdischarge sleep, except that the lid can wake it. So if shipping drifts below 3.15 V, nothing changes until someone taps it. That wake reads the cell and goes into the dead sleep, with no peek, and from there into overdischarge once its readings confirm it. A year in shipping at about 30 µA is about 260 mAh, so a cell put away near empty can still sit below 3.15 V unnoticed until then.

The C6 keeps its RTC slow clock, the LP timer counter and RTC RAM running in every deep sleep. IDF can't power them down on this chip (there's no RTC memory power-down option for it). They're part of the deep-sleep current, not something added on top. Nothing else runs in shipping or overdischarge: no timer wake, no ULP, no peripherals, no radio.

## USB: power and data are separate

- **USB power** is the VBUS rail, read digitally on IO4 (0.6 × VBUS, high above about 4.1 V). It's the only USB input that any power or battery decision uses:
  - the battery levels don't apply while it's there, because VSYS is then the charger;
  - in every deep sleep it's an ext1 wake: appearing in all of them, going in all but overdischarge;
  - in light sleep it's read whenever something else wakes the chip.
  A power bank, a charger and a computer all look the same here.
- **VBUS present doesn't mean there's enough power** to charge the cell and run. In the lower battery levels (dead, overdischarge) and the lower power modes, don't assume it does: a supply can hold VBUS high and still give too little, and the cell would go on draining. In the higher ones the assumption is fine. So dead and overdischarge sleep by their own rules whatever is on USB, a working data connection included.
- **USB data** means a computer has enumerated the button and sends it a frame every millisecond (`usb_lock_update` in `src/main.c`):
  - **On, peek and auto-off:** the button holds itself awake for 30 s after USB power appears, a start, or turning on from off, so a computer can enumerate it, and then for as long as the frames come. (Auto-off's display flash is not one of these: it holds nothing awake.)
  - **Off:** never held awake for USB, computer or not. It may be charging from a power bank, which mustn't be flattened.
  - **Off the bus whenever it isn't held awake** (from 2026-12-29), D+ let go as with the cable out. Light sleep takes the USB pad down and each wake puts it back, so before, a computer saw a device come and go many times a second without ever answering, and Windows gave up on the port until a replug (seen with the buttons off, plugged in). This holds nothing awake itself.
  - **"Stay awake while on"** keeps it on the bus too, for as long as that setting keeps it awake with USB power there.
  - **After the computer has slept,** it finds the button gone: turning it on from off, Reboot on the page, or a replug brings it back.
  - D+ has two pull-ups, the USB block's and the pad's own, and both have to go for a hub to see it leave (`usb_bus`).
  - **Deep sleeps:** data counts for nothing. The USB peripheral is off and only the VBUS rail can wake the chip.

## Idle times (settings, config bytes 38–45)

| Setting | Default | Effect |
|---|---|---|
| Half the LEDs | 11 min | every second ring and strip LED off |
| Dim | 31 min | 10 % brightness |
| Auto-off | 61 min | dark, still in the game and network (11 min at most when low) |
| Off | 121 min | auto-off becomes off; not while a countdown runs on this button (a count-up runs on while off) |

Idle means no press and no BLE command on this button.

## Not done yet

- **Network-wide idle rule:** if every timer the button can see in the network is paused, unstarted or finished, go to off 11 min after the last event (a tick, a local tap, entering auto-off). It needs the button to track the other buttons' hot state, which it relays but doesn't keep. For now each button only looks at its own countdown.
- **Auto-off with a shrinking network** (for multi-day events where the network stops at night):
  - After some idle time in auto-off, leave the network: join no one, but keep advertising and accepting on Coded.
  - Every 3–6 min, drop a link to another button that also reports auto-off. Links to on buttons stay, so the network never splits while someone is still playing.
  - When every button is in auto-off, the links fall to zero, and every button still accepts incoming connections.
  - A tap turns one button on. It connects out, and wake commands go out one hop at a time until all are on again.
  - Until then, auto-off keeps the network exactly as on, because there can be fast traffic on one side and an admin watching from the other.
- **Measuring:** none of the currents are measured yet: on, auto-off, off and each deep sleep.
- **Storage charge on USB** (design/plans.md): unchanged.

## Wake time while on or off (BLE)

- **Where it goes** (all four, 2026-12-29, on battery with light sleep allowed: 37–45 minutes on and 31–45 in
  auto-off, 3D42 only 9 and 7; device scanning off, 4 nodes, tracker period 1 s, 2 periods a window): awake 61–65 % on, 45–47 % in
  auto-off. By the schedule and the wake counts:
  - about 26 %: ranging, 760 ms of Wi-Fi every 2.76 s (every 9 s until 2026-12-22, about 8 %);
  - about 4 %: the mesh scan, 600 ms every 14.4 s;
  - about 15 %: BLE, some 12 wakes a second, most 5–20 ms long, for a radio event of 1–3 ms. The controller wakes 3.2 ms
    ahead of each (`BLE_RTC_DELAY_US_LIGHT_SLEEP`). They're the legacy advert every 100–150 ms (for phones), the Coded
    one every 500–550 ms, and each button link's interval (225–275 ms since November), with 3 links each. Both ends of
    a link wake at the same moment, so awake LEDs flash in pairs;
  - on only, about 16 %: the game loop's passes, every 20 ms (from 2026-12-29 two each half blink of the colon, 62 ms).

- **Other devices scanning:** an active scanner (any phone with Bluetooth on scans now and then) answers our adverts with scan requests, and the controller replies. That stretches an advert event by a fraction of a millisecond. It's handled inside the radio's own wake for that advert, so it adds little and doesn't wake the CPU for longer.
- **Our own scanning while on:** this costs much more. The network scans (the "extended discovery" in the log every few seconds) and keeps Coded adverts going, so on and auto-off spend far more time awake than off.
- **Connections:** each link wakes the radio every interval (30–50 ms to phones while on, 400–500 ms while off). A phone left connected keeps that going, which is why Power off on the page now lets go of the link.
- **Settling after boot:** the high wake rate in the first few minutes after a boot or a connection is the network forming. That means scans, connection setup, parameter updates (with retries every 5 s), and the state and config resyncs. It settles once the links are stable.

## Radio-start faults (2026-12-01)

Units left off overnight were found looping for hours: radio start hung, the 6 s guard aborted (panic, core dump, reset), and the next start hung the same way, about every 16.6 s (unit 4: 1271 hangs, 97 brown-out resets, since power-on). JTAG on a unit without the guard showed where: libphy's `ram_set_chan_freq_sw_start` polls bit 8 of 0x600A00CC (an RF ready bit) with no timeout. Unit 2's wake log shows the first one: a brown-out reset while off (cell 4.0 V at rest), then the radio start 141 ms later hung. A panic reset doesn't clear it. On the same boot, a radio start from on (about 2.3 s after the reset, with the peripherals powered and the startup sound playing) worked. Not yet known: what causes the brown-out, and which difference makes the start from on work.

What the firmware does now (`s_rec_n` in `src/main.c`, each step a `DEV_REC` diagnostics event):
- The radio starts 500 ms after start-up at the earliest (it was about 150 ms after a reset in off).
- Every fault: the guard aborts as before (core dump), and the start after that panic deep-sleeps for 1 s with only the timer armed before anything else starts, so the PMU powers the HP and modem domains down. Then it carries on as after the reset.
- A second fault in a row: an on-style start (peripherals powered, displays and LEDs lit, no sound), the radio started then, and back to the mode it was in.
- A third fault in a run: blocked until a press turns it on. No radio, and off becomes the low battery's deep sleep (a press peeks as from there and can turn it on). Any fault in the current run with the battery low or worse: no radio for that start.
- A run is faults each within 10 min of the one before. A radio that starts doesn't end it, so fault, start, fault, start still escalates; a fault more than 10 min after the last starts again at 1. A press that turns it on clears the count and the block.

PWR_EN (IO5) is at the weakest pad drive (about 5 mA), awake and in the deep-sleep hold. A rise goes through the pad's pull-up (about 45k against the 100k pull-down: about 2.3 V on the AO3400 gate) for 200 us first, then the drive. Every write to PWR_EN goes through `pwr_en_write` (a write of the level it's at does nothing), including the charging hold through deep sleep, which raises it that way and then freezes the pad with the LP pad hold (no switch to the RTC mux). (16f87d4 set the output register high while the pin was still an output, so its rise was the full-speed edge at the weakest drive, not the pull-up: the night of 2026-12-01 ran without the soft start.) The suspected brown-out: 3V3_SW (10.2 uF, discharged while off) shares charge with the MCU rail (about 25 uF) when its AO3401 closes, about 3.3 x 25 / 35 = 2.3 V on its own, under the 2.51 V detector, unless the LDO fills it as fast. PWR_EN rises at every peek, every rest reading (each start, 10 s into off and then hourly) and every auto-off flash (every 20 s), and failures came sooner in auto-off (within about an hour) than in off (8 to 24 h). The radio starts that worked after a fault (from on, or with USB's charge hold) all had PWR_EN on at the time.

Fault list (diagnostics): each abnormal reset (brown-out, panic, watchdog) adds the RTC diagnostics record and the wake log, as they were at that reset, to a list in NVS (`f0`..`f9`). It keeps the first 10 and then writes nothing more, so a repeating fault can't wear the flash and the first one, which shows how it started, is kept. A new firmware image and default settings (BOOT 8 s, or the page) clear it, with the RTC record and the wake log. It replaces the single "diag" copy, which every abnormal reset overwrote. Read it with `esptool read-flash 0x9000 0x6000 nvs.bin` and `tools/diag_read.py nvs.bin`.

Core dumps: the radio guard writes only the first since the last clear (counted in NVS, "cd", at the start after a panic reset); after it, it resets with the same reset reason but without a dump. Other panics (an assert, a bad access) write one each, over whatever the coredump partition held. The task watchdog keeps its own (from 2026-12-10): its first dump since the last clear is copied at the next start into the "wdtdump" partition (0x610000: a 16-byte header, then the dump as the coredump partition holds it), where later panics don't overwrite it; after that, watchdog resets go without a dump. A new image and default settings reset the count and forget the kept watchdog dump; the coredump partition's dump stays until the next one overwrites it.

# To do

Internal list. Newest first within each section. (docs/ is the GitHub Pages site; design/ is only seen by people reading the repo.)

## Next session (written 2026-12-01 evening, before a context compaction)

State: units 1 (D4:05:92:B4:05:98), 2 (D4:05:92:B4:10:50), 4 (D4:05:92:B5:5D:FC) all on d26bc43 (built as describe "useful-revert-the-rest-12-gd26b"), put into off 2026-12-01 evening with cells at 97 %, 89 %, 93 % (units 1, 2, 4 in that order as reported), to see the drain overnight. On d26bc43 they will brown out on PWR_EN rises (peeks, rest readings); after 3 radio faults in a run the radio is blocked and off becomes the low deep sleep, so the cells should stay safe. A tap from a deep sleep shows nothing (peek bug below); a double tap reaches on.

Reading a unit (scratchpad tools, rebuild if lost): JTAG LP RAM dump with OpenOCD (`~/.espressif/tools/openocd-esp32/v0.12.0-esp32-20260703`, `-c "adapter serial <MAC>" -f board/esp32c6-builtin.cfg`, `init; halt; dump_image lp.bin 0x50000000 0x4000; resume`) then `tools/diag_read.py lp.bin` (no reset); then the fault list: `esptool --chip esp32c6 --port <COM> read-flash 0x9000 0x6000 nvs.bin`, `tools/diag_read.py nvs.bin` (resets the unit; RTC RAM survives). Map COM ports to MACs through the PnP parent device; flash with `PYTHONIOENCODING=utf-8` or PlatformIO's pipe crashes on esptool's progress bar and the upload stalls.

In order:
1. Read the three units (cell levels, fault lists, wake logs).
2. Fix the deep-sleep peek bug (below).
3. Recovery: start the radio the way on does, startup sound included (quieter?), instead of lights only; then narrow down what part of it matters.
4. Stop the brown-out: the 3V3_SW precharge through the DIO/CLK pull-ups (below), and/or the hardware bodge once fitted. Decide whether to keep the PWR_EN pull-up stage (it made the brown-outs show up sooner).
5. Then the rest of this list.

## Radio-start fault / brown-out (2026-12-01)

Background: design/power-lifecycle.md, "Radio-start faults".

- **Result, d26bc43 (pull-up then weakest drive), evening 2026-12-01: worse.** All 3 units browned out within minutes, every one at a PWR_EN rise (fault lists): units 1 and 4 at a peek ("off -> peek", then the reset before the battery sound), unit 2 at off's first rest reading 10 s after a peek; unit 4's next start browned out again at its start-up rest reading. Cells 4.09-4.15 V. Charge sharing onto 3V3_SW is the cause. Likely why it got worse: the pull-up stretched the dip from ns to us, long enough for the sampled brown-out detector to catch it, but nowhere near long enough for the LDO to fill it. With the hard edge the dip may have been too short to register, while the 3.3 V RF still got upset now and then (the 8-24 h failures). The digital core runs from the chip's own internal regulator, so it rides through a short dip on 3.3 V better than the RF does.
- **Recovery result, same evening: the recovery deep sleep (1 s) and the on-style start without sound did not clear the radio hang** (3 of 3 units: brown-out, hang, sleep, hang, lights, hang, blocked). A tap into on, which plays the startup sound before the radio starts, cleared it every time, including straight from a deep-sleep wake. IDF's PHY start uses no calibration after a deep-sleep wake and partial otherwise (phy_init.c), so calibration doesn't explain it. Next: make the recovery start the same as on, sound included (quieter?), then narrow down which part matters.
- **Bug: a tap never peeks from a deep sleep** (since 43486d8, 2026-11-22). The start-up sets `s_pwr = PWR_PEEK` as a placeholder, so `power_set(PWR_PEEK)` returns at once: nothing powered, nothing shown; it stays awake dark while held and sleeps after release (a double tap still reaches on). Exposed by the third-fault block sending off to the low sleep. Fix: make the first `power_set` at start-up always do the full set-up.
- **Hardware bodge (rev 1): bulk capacitance on unswitched 3V3**, at the MCU end of the long trace. Sharing alone: 3.3 x C / (C + 10.2 uF); about 100 uF effective (after DC-bias derating: a 10 uF 0805 at 3.3 V is often 5-6 uF) keeps it near 3.0 V. Considered: 0.1 ohm between the LDO side (where 3V3_SW's AO3401 taps it) and a new MCU-side bank, to keep the bank's charge from the 3V3_SW caps. Too small: the LDO-side node drops to about 3.3 x 10 / 20 = 1.65 V, the bank (100 uF) empties into it with a time constant of about 2 us, and the LDO needs about 34 us at its ~1 A limit to fill 3V3_SW (about 34 uC). Isolating the bank needs about 1 ohm, about 0.3 V at the C6's TX peaks. Better: the resistor in 3V3_SW's branch, about 3.3 ohm (sharing current capped near 1 A, inside the LDO's limit, time constant about 34 us), costing about 0.26 V at 80 mA of display (about 0.5 V at the GN1650's 150 mA maximum); with the bulk caps too. Next revision: RC on the AO3401 gates.
- **Nothing important during a PWR_EN rise.** Keep flash writes (NVS, the fault list) and the radio start out of a window around each rise (the dip comes as the AO3401 gates cross threshold, inside the 200 us pull-up stage today; check how long the rails take to settle). The radio already running can't be held off.
- **Firmware: prefer the 3V3_SW precharge (below) over the pulse ladder.** The ladder can only stretch the edge to a few us, which is exactly the range that made it worse.
- **Dead without regular wakes (to consider in detail first).** Dead could stop its hourly checks and only look when a tap or USB wakes it, as overdischarge already never reads the cell: asleep, it drains at the same rate either way. Interacts with the overdischarge entry run (it counts dead's readings) and with the charge hold on USB.

- **Test plan.** 2026-12-01 night: units 1, 2, 4 left off on 16f87d4 (500 ms radio delay, recovery sleep and escalation, PWR_EN weakest drive, fault list in NVS; its pull-up stage was broken, so no soft start: the drive-only night). Next: read the fault lists (`esptool read-flash 0x9000 0x6000 nvs.bin`, `tools/diag_read.py nvs.bin`) and the live RTC record (JTAG LP dump). If no fault: a night without the soft start (drive only) to see whether that was the fix. If that fails and the soft start held, keep it and add the pulse ladder below.
- **PWR_EN rise ladder** (deprioritised: see above): pull-up, off, pull-up, drive, with short delays, as the nearest thing to a slower ramp. Limits: the AO3400 gate holds each pulse's charge (it charges through the pad, about 60 pC per 12.5 ns at the weakest drive, about +90 mV, and discharges only through the 100k pull-down, about 70 us), and its subthreshold current rises about a decade per 80-100 mV, so the AO3401 gates (100k pull-ups, about 33 uA) still swing within one or two steps. RMT (12.5 ns), the sigma-delta modulator (PDM up to 80 MHz) or LEDC can drive IO5 through the GPIO matrix if a pulse train is wanted; pulls can only be switched by CPU writes. Expect a few us of stretch at best; tens of us needs an RC on the AO3401 gates or a series resistor in the AO3400 drain (next revision).
- **3V3_SW precharge (maybe).** Before PWR_EN rises, the ESP's internal pull-ups (about 45k) on DIO1/2 and CLK1/2 (open-drain, 5.1k pull-ups to 3V3_SW) feed about 66 uA each, about 0.26 mA in all, into 3V3_SW's 10.2 uF (time constant about 0.13 s); each line sits about 0.33 V above the rail, inside the GN1650's input limit (VDD + 0.5 V). How far it gets depends on the GN1650's draw at low VDD. At 3.0 V the sharing dip would be about 90 mV instead of about 1 V. Needs about 0.5 s before each rise (or held on in auto-off), and the pins set to keep their pulls in light sleep.
- **Dip measurement with the brown-out detector.** Around one PWR_EN rise, raise the detector's threshold (levels 2.76 / 2.92 / 3.10 / 3.27 V) with its reset masked, then read its raw interrupt flag: the depth of the dip per edge, on the board. (The ADC can't see it: about 100 ksps at best, no channel on the 3.3 V rail, and the VSYS divider is filtered at about 5 ms.)
- **Why a radio start with PWR_EN off fails after a fault.** Every start that worked after a fault had PWR_EN on during the radio start (on, peek to on, USB's charge hold); every one in the loops had it off. Suspects: pins driven into unpowered parts (LED DIN IO10, AMP_EN IO11, PDM IO18, the display lines). The second-fault on-style start powers PWR_EN first.
- ~~Core dumps only until N~~: done, the first one only (design/power-lifecycle.md). Other panics (an assert, a bad access) still write one each: only the guard and the task watchdog go through the check.

## Safe mode

- **Reset-loop detector:** N abnormal resets (any cause) within X min goes to the low battery's deep sleep with nothing started, until a tap. Covers the low-battery lock-ups seen earlier, not just the radio.
- **LP watchdog** as a backstop for a main loop that's blocked (not spinning: the task watchdog only catches spins, through the idle task). Fed every loop pass: a long timeout before off's hour-long waits, a short one otherwise; off before deep sleep. No LP core needed (it would add current when running, and as a wake source keeps its domain powered: never in overdischarge).

## Battery levels as durable states

- Low and dead as states with transition rules (like overdischarge), not only a level worked out from the latest estimate. Today the level is in RAM, carried through deep sleep only as the sleep's kind, and a reset starts at normal until the next reading; only overdischarge is latched. Example to handle: a sag at start-up reads low, then a few seconds later the cell reads fine and the radio starts.

## Lines

- **Power-off hold must not form a line.** Holding several buttons together to the reset point and on to the power-off point formed a line (and turned them off). Wanted:
  - Holding into the hold/off stage and letting go before power-off completes still forms the line (all the colours etc. as now).
  - A button still held when power-off completes is out of the line: only the ones that let go form it, with no missing members.
  - Turning off says goodbye to the network (so the others drop it).
  - For the first 10 s after forming, check for missing members: any button that doesn't report the formation complete (an acknowledgement, or the line's state version) is dropped.

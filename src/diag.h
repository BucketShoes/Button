// Diagnostics for faults nobody is watching: kept in RTC RAM (through every reset but a power-on), and
// added to a fault list in NVS at the start after an abnormal reset (the first 10 kept, then nothing more
// written), so a later cell swap doesn't lose it and a repeating fault doesn't overwrite how it started.
//  - a ring of recent events (power changes, USB, PWR_EN, sounds, radio start, battery readings, deep
//    sleeps, what each start decided), each with the LP timer in ms;
//  - a heartbeat written every loop pass and at each radio-start step (where it was if it stops);
//  - what the brown-out interrupt saw (from IDF's brown-out ISR, just before its reset);
//  - the radio-start guard: if BLE start-up hasn't finished in DIAG_RADIO_GUARD_MS, a snapshot of the
//    radio and power registers, then abort() (a panic: core dump to flash, then a software reset; a
//    software reset of a stuck unit, done over JTAG, started the radio normally).
// tools/diag_read.py decodes it from an LP RAM dump (JTAG) or from the NVS copy.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum {
    DEV_BOOT = 1,   // a = esp_reset_reason, b = boot count
    DEV_COME,       // where the start went: a = pwr_t, b = DIAG_COME_* | restored pwr << 8 (0xff none)
    DEV_PWR,        // power_set: a = from, b = to
    DEV_USB,        // a = 1 USB power appeared, 0 went, 3 awake-for-USB lock on, 4 lock off; b = VBUS mV
    DEV_PWREN,      // a = PWR_EN level
    DEV_SOUND,      // a = slot, b = notes (0 = stop)
    DEV_RADIO,      // a = radio-start step (DIAG_RADIO_*)
    DEV_BATT,       // b = rest reading, mV
    DEV_DEEP,       // a = deep_t, b = 1 straight back
    DEV_HANG,       // radio start didn't finish: a = step
    DEV_BOD_TEST,   // a = test kind
    DEV_VOL,        // b = volume applied
    DEV_OVER,       // a rest reading: a = readings under overdischarge in a row (0: this one ended the run; 255: the first since overdischarge, still under: back), b = mV
    DEV_REC,        // radio-start fault recovery (main.c, rec_*): a = DIAG_REC_*, b = faults in a row
    DEV_STARVED,    // NimBLE's buffer pool empty 30 s, restarting: a = links, b = controller ACL credits left
    DEV_STAY_AWAKE, // a crash (a = esp_reset_reason) with light sleep allowed while on: the setting is back to awake
};
enum {
    DIAG_REC_CLEAR = 0,  // the radio started after a fault in the current run (the count stays: a 10 min window)
    DIAG_REC_SLEEP,      // the recovery deep sleep, the start after the fault's panic reset
    DIAG_REC_WOKE,       // out of it: carrying on as after the fault
    DIAG_REC_LIGHTS,     // second fault in a row: the on-style start (displays, LEDs, then the radio)
    DIAG_REC_BLOCKED,    // third in a run (kept until a press turns it on), or any with the battery low or worse: no radio
    DIAG_REC_USER_ON,    // turned on by a press: the block and the count cleared, the radio tried again
};
enum { DIAG_COME_RESTORED = 1, DIAG_COME_NEW_FW, DIAG_COME_INTENT_ON, DIAG_COME_INTENT_OFF, DIAG_COME_SHIP, DIAG_COME_DEEP };
enum {
    DIAG_RADIO_START = 1,  // radio_start, before ble_init
    DIAG_RADIO_PORT,       // before nimble_port_init (controller + PHY start)
    DIAG_RADIO_PORT_DONE,  // nimble_port_init returned
    DIAG_RADIO_GATT,       // services registered
    DIAG_RADIO_HOST,       // host task started
    DIAG_RADIO_MESH,       // ble_init returned, before mesh_init
    DIAG_RADIO_DONE,
};
// Heartbeat flags.
enum {
    DIAG_F_USB = 1, DIAG_F_PERIPH = 2, DIAG_F_PWREN = 4, DIAG_F_AUDIO = 8, DIAG_F_RADIO = 16,
    DIAG_F_USB_LOCK = 32, DIAG_F_USB_HOST = 64,
};

void diag_init(int reset_reason, uint32_t boot_count);  // first thing in app_main
// Once NVS is up: after an abnormal reset, add the record and the wake log (wlog: its characteristic value)
// to the fault list in NVS, if it isn't full (the first 10 since it was cleared are kept; see diag.c).
void diag_persist(const uint8_t *wlog, size_t wlog_len);
void diag_clear(void);  // the RTC record and the fault list: a new firmware image, default settings
void diag_ev(uint8_t kind, uint8_t a, uint16_t b);
void diag_beat(uint8_t pwr, uint8_t flags);              // every loop pass
void diag_radio(uint8_t step);                           // radio-start steps; DIAG_RADIO_DONE disarms the guard
void diag_set_hang_hook(void (*fn)(void));               // called by the guard just before its abort() (esp_timer task)
// Tests, asked for by writing diag_t.test over JTAG: 1 = the brown-out threshold raised to level 0, the
// highest, for 500 ms (meant to make a real brown-out interrupt at a good supply, but on units 1 and 4
// the rail is above even level 0, so it doesn't trip); 2 = the software reset IDF's brown-out ISR
// does, with its hint (on unit 4 the radio then started normally).
// Returns the test asked for (cleared), 0 none.
int diag_test_take(void);
void diag_test_run(int kind);

// Persistent settings (NVS), also the BLE config characteristic payload.
// Layout is part of the BLE protocol (see design/ble-protocol.md and docs/index.html):
// keep it packed, little-endian, and bump CONFIG_VERSION on any change.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define CONFIG_VERSION 10
// Idle times can't be longer than this: idle_ms() is a signed 32-bit ms difference (24.8 days).
#define CONFIG_IDLE_MAX_MIN (24 * 24 * 60)  // 24 days

// MODE_DISTANCE (from 2026-12-22): the game runs as teams only, and the displays show FTM distances to the nodes
// beside it (main.c, "distance mode"), the team LEDs how many readings were valid.
enum { MODE_TEAMS = 0, MODE_ONE_TIMER = 1, MODE_TWO_TIMERS = 2, MODE_DISTANCE = 3 };
#include "sounds.h"  // SOUNDS_*: the sound set (byte 2)

typedef struct __attribute__((packed)) {
    uint8_t version;              //  0 CONFIG_VERSION
    uint8_t mode;                 //  1 MODE_* (a build before 2026-12-22 takes 3, distance, as two timers)
    uint8_t sound_set;            //  2 SOUNDS_*: the capture build-up, captures, countdown and win
    // Byte 3, bit fields from bit 0 (GCC allocates them from the least significant bit on these little-endian chips).
    uint8_t count_up : 1;         //  3 bit0: 0 = count down to 0, 1 = count up (to duration, 0 = no limit)
    uint8_t show_numbers : 1;     //    bit1: 1 = clocks on the displays, 0 = hidden (admins see them in the page)
    uint8_t initial_owner : 2;    //    bits 2-3: after reset: 0 uncaptured, 1 team 1, 2 team 2
    uint8_t default_capture : 2;  //    bits 4-5: first capture of an uncaptured button (no taps): 0 random, 1, 2
    uint8_t awake_led : 1;        //    bit6: debug: red LED lit while out of light sleep
    uint8_t spare : 1;            //    bit7: 0 (was a debug setting, 2026-12-14: the Wi-Fi station kept started)
    uint8_t volume;               //  4 master volume, percent: 0..100 = -40..0 dB, up to 125 = +10 dB
    uint16_t hold_ms;             //  5 hold to capture
    uint8_t led_level;            //  7 0..255 LED brightness scale
    uint32_t duration_ms[2];      //  8, 12 per team; one timer uses [0]
    uint8_t colour[2][3];         // 16, 19 RGB
    char name[16];                // 22 NUL-terminated, empty = default "Button-XXXX"
    // Idle times in minutes (idle = no press, no page command); 0 = never, CONFIG_IDLE_MAX_MIN at most.
    uint16_t sparse_min;          // 38 every 2nd LED off (default 11)
    uint16_t dim_min;             // 40 10 % brightness (31)
    uint16_t auto_off_min;        // 42 auto-off: dark, still in the game and the network; a tap is back (61)
    uint16_t switch_off_min;      // 44 auto-off becomes off, out of the network (121); not with a countdown running
    // Version 6: BLE devices heard (trackers, phones; design/trackers.md). Scanning runs while on or auto-off.
    uint8_t scan_flags;           // 46 bit0: scan for devices (1), bit1: send what it hears to the network (1),
                                  //    bit2: range other nodes with Wi-Fi FTM, for the map (1; design/map.md),
                                  //    bit3: light sleep allowed while on, peeking or auto-off (0: stays awake;
                                  //    main.c usb_lock_update. Cleared after a crash caught with it allowed),
                                  //    bit4: PWR_EN held on while on or auto-off, as on USB (1, from 2026-12-20; 0
                                  //    before then: auto-off opened it between its display flashes; main.c pwr_hold)
    uint8_t report_ds;            // 47 how often it sends, in 100 ms (10: every second; 1..100)
    // Version 7: this node's own FTM offset (its radio's delays: its share of every range it's in), in cm, set by
    // the page's Calibrate or by hand. The page takes it off; ranges are reported raw. Kept through Defaults: it's
    // a measurement of this board, not a game setting.
    int16_t ftm_offset_cm;        // 48
    // Version 8: Wi-Fi transmit power (FTM ranging), in 0.25 dBm (IDF's unit): one of IDF's steps, CONFIG_TX_STEPS
    // (2, 5, 7, 8.5, 11, 13, 14, 15, 16.5, 18, 20 dBm; default 34, 8.5 dBm). Anything else is taken down to a step.
    uint8_t wifi_tx_qdbm;         // 50
    // Version 9 (2026-12-23): the radio schedule (ftm.c, design/map.md "Radio schedule"). One for the whole network:
    // every node keeps the newest (sched_ds, then sched_by) it has heard, from any node's settings, and the schedule
    // follows it from 15 s after sched_ds. A settings write changes these only when it carries this node's own
    // sched_ds and sched_by (the page's copy is up to date); then this node stamps it.
    uint8_t ftm_dir;              // 51 ranging per window: 0 auto (both ways if that window is 1600 ms or less), 1 one
                                  //    way (the two ways in turn, window by window), 2 both ways
    uint8_t scan_spans;           // 52 BLE device scan between windows, in spans of span_ms (1..60; default 1; version
                                  //    9: of 1000 ms)
    uint8_t coded_every;          // 53 a Coded scan for other buttons after every this many windows (0 auto: as many
                                  //    as fit in 15 s, at least 1)
    uint32_t sched_ds;            // 54 network time of the last change to the three above, 100 ms (0: never changed)
    uint16_t sched_by;            // 58 the node that changed them
    uint16_t span_ms;             // 60 version 10 (2026-12-23): a span of the BLE device scan, ms (100..60000; default
                                  //    1000): a scan-log record each, so how often what's heard is put down
} config_t;                       // 62 bytes

#define CONFIG_SCAN 1
#define CONFIG_REPORT 2
#define CONFIG_FTM 4
#define CONFIG_PWR_HOLD 16  // (from 2026-12-20; set by default) PWR_EN held on while on or auto-off, as on USB
#define CONFIG_SLEEP_ON 8  // (set by default from 2026-12-18; until then clear by default: stays awake while on)
#define CONFIG_V5_LEN 46
#define CONFIG_V6_LEN 48
#define CONFIG_V7_LEN 50
#define CONFIG_V8_LEN 51
#define CONFIG_V9_LEN 60
#define CONFIG_SPAN_MIN 100
#define CONFIG_SPAN_MAX 60000
#define CONFIG_SPANS_MAX 60
#define CONFIG_TX_STEPS {8, 20, 28, 34, 44, 52, 56, 60, 66, 72, 80}  // IDF esp_wifi_set_max_tx_power's, 0.25 dBm
#define CONFIG_TX_DEFAULT 34  // 8.5 dBm

_Static_assert(sizeof(config_t) == 62, "config_t layout is part of the BLE protocol");
_Static_assert(__builtin_offsetof(config_t, volume) == 4, "the flags must share byte 3");
_Static_assert(__builtin_offsetof(config_t, sparse_min) == 38, "config_t layout is part of the BLE protocol");
#define CONFIG_VOLUME_MAX 125

void config_defaults(config_t *c);
void config_sanitise(config_t *c);  // clamps everything into range
void config_load(config_t *c);      // defaults if nothing (valid) is stored
void config_save(const config_t *c);
// The power state the user last chose (0 on, 1 off, 2 shipping), kept apart from the settings so
// Defaults doesn't touch it. Missing: on. Call after config_load (which starts NVS).
uint8_t config_load_power(void);
void config_save_power(uint8_t p);
// True once after each new firmware image (it stores the image's hash).
bool config_firmware_changed(void);
// Small blobs in the same NVS namespace (the saved game). Load is true only for exactly n bytes.
bool config_blob_load(const char *key, void *p, size_t n);
void config_blob_save(const char *key, const void *p, size_t n);  // skips an unchanged value
void config_blob_erase(const char *key);

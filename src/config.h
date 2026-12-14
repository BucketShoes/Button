// Persistent settings (NVS), also the BLE config characteristic payload.
// Layout is part of the BLE protocol (see design/ble-protocol.md and docs/index.html):
// keep it packed, little-endian, and bump CONFIG_VERSION on any change.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define CONFIG_VERSION 7
// Idle times can't be longer than this: idle_ms() is a signed 32-bit ms difference (24.8 days).
#define CONFIG_IDLE_MAX_MIN (24 * 24 * 60)  // 24 days

enum { MODE_TEAMS = 0, MODE_ONE_TIMER = 1, MODE_TWO_TIMERS = 2 };
#include "sounds.h"  // SOUNDS_*: the sound set (byte 2)

typedef struct __attribute__((packed)) {
    uint8_t version;              //  0 CONFIG_VERSION
    uint8_t mode;                 //  1 MODE_*
    uint8_t sound_set;            //  2 SOUNDS_*: the capture build-up, captures, countdown and win
    // Byte 3, bit fields from bit 0 (GCC allocates them from the least significant bit on these little-endian chips).
    uint8_t count_up : 1;         //  3 bit0: 0 = count down to 0, 1 = count up (to duration, 0 = no limit)
    uint8_t show_numbers : 1;     //    bit1: 1 = clocks on the displays, 0 = hidden (admins see them in the page)
    uint8_t initial_owner : 2;    //    bits 2-3: after reset: 0 uncaptured, 1 team 1, 2 team 2
    uint8_t default_capture : 2;  //    bits 4-5: first capture of an uncaptured button (no taps): 0 random, 1, 2
    uint8_t awake_led : 1;        //    bit6: debug: red LED lit while out of light sleep
    uint8_t sta_kept : 1;         //    bit7: debug: the Wi-Fi station kept started while ranging is on (to see whether
                                  //    an idle station lets the chip sleep), not only around its own turns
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
                                  //    bits 4-5: FTM test rounds in place of the usual ones (CONFIG_FTM_TEST_*; ftm.c),
                                  //    bits 6-7: when the test's initiators ask, after the responder's AP comes up
                                  //    (CONFIG_FTM_ASK_*)
    uint8_t report_ds;            // 47 how often it sends, in 100 ms (10: every second; 1..100)
    // Version 7: this node's own FTM offset (its radio's delays: its share of every range it's in), in cm, set by
    // the page's Calibrate or by hand. The page takes it off; ranges are reported raw. Kept through Defaults: it's
    // a measurement of this board, not a game setting.
    int16_t ftm_offset_cm;        // 48
} config_t;                       // 50 bytes

#define CONFIG_SCAN 1
#define CONFIG_REPORT 2
#define CONFIG_FTM 4
#define CONFIG_SLEEP_ON 8  // (0, the default and what older pages write: stays awake while on)
#define CONFIG_FTM_TEST_SHIFT 4  // 0: off, 1: every initiator at once, 2: one at a time, 3: the two in alternate rounds
#define CONFIG_FTM_TEST_MASK (3 << CONFIG_FTM_TEST_SHIFT)
#define CONFIG_FTM_ASK_SHIFT 6   // 0: 200 ms, 1: 20 ms, 2: 500 ms, 3: 900 ms
#define CONFIG_FTM_ASK_MASK (3 << CONFIG_FTM_ASK_SHIFT)
#define CONFIG_V5_LEN 46
#define CONFIG_V6_LEN 48

_Static_assert(sizeof(config_t) == 50, "config_t layout is part of the BLE protocol");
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

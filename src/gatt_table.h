// The GATT services of the app (ble.c) and of the update loader (loader/src/main.c): the same table in both, in the
// same order. They have the same Bluetooth address, so a page that was given the button once can connect to either
// (design/update.md), and a phone keeps an address's table (handles) from one connection to the next: with one table
// it's right for both. So change it here only, and add at the end (the loader is only replaced over USB: an older
// one has the table of its time). Each answers its own service: the app says "app" at the loader's info and refuses
// the rest, the loader lets go of whoever uses the app's.
#pragma once
#include "host/ble_hs.h"

// 5c0b00NN-7a1e-4d2b-9f3a-6b1e2d3c4f50 (NimBLE wants the bytes little-endian).
#define BTN_UUID(n) \
    BLE_UUID128_INIT(0x50, 0x4f, 0x3c, 0x2d, 0x1e, 0x6b, 0x3a, 0x9f, 0x2b, 0x4d, 0x1e, 0x7a, (n), 0x00, 0x0b, 0x5c)
#define APP_SVC 0x01
#define LDR_SVC 0x20

#define GF_R BLE_GATT_CHR_F_READ
#define GF_W BLE_GATT_CHR_F_WRITE
#define GF_WN BLE_GATT_CHR_F_WRITE_NO_RSP
#define GF_N BLE_GATT_CHR_F_NOTIFY

// X(name, the UUID's NN, flags)
#define APP_CHRS(X)                    \
    X(STATE, 0x02, GF_R | GF_N)        \
    X(CONFIG, 0x03, GF_R | GF_W | GF_N) \
    X(CMD, 0x04, GF_W)                 \
    X(LINK, 0x05, GF_R)                \
    X(NET, 0x06, GF_W | GF_WN | GF_N)  /* network frames: centrals (phones, buttons) write them, we notify ours to */ \
                                       /* them. The CCCD follows the value handle (button centrals rely on that) */  \
    X(WAKES, 0x07, GF_R)               /* the wake log (main.c wake_log_read), filled by the reader */ \
    X(STATS, 0x08, GF_R)               /* radio and wake counters (stats.c) */ \
    X(FW, 0x09, GF_R)                  /* text: the firmware, its board, its loader (chr_access) */ \
    X(DETAIL, 0x0a, GF_R)              /* radio stats since the start, and the scan chain log (stats.c) */ \
    X(USB, 0x0b, GF_R)                 /* USB debug status (main.c usb_debug_read; design/ble-protocol.md, op 26) */

#define LDR_CHRS(X)                      \
    X(LDR_INFO, 0x21, GF_R)              \
    X(LDR_CTL, 0x22, GF_R | GF_W | GF_N) \
    X(LDR_DATA, 0x23, GF_WN)

#define GATT_ENUM(name, nn, fl) CHR_##name,
enum { CHR_NONE = 0, APP_CHRS(GATT_ENUM) LDR_CHRS(GATT_ENUM) };

// For the table itself: each file has a gatt_h[CHR_...] of its own for the value handles.
#define GATT_CHR(name, nn, fl) \
    {.uuid = BLE_UUID128_DECLARE(0x50, 0x4f, 0x3c, 0x2d, 0x1e, 0x6b, 0x3a, 0x9f, 0x2b, 0x4d, 0x1e, 0x7a, (nn), 0x00, 0x0b, 0x5c), \
     .access_cb = chr_access, .arg = (void *)CHR_##name, .flags = (fl), .val_handle = &gatt_h[CHR_##name]},
#define GATT_SVC(nn, CHRS) \
    {.type = BLE_GATT_SVC_TYPE_PRIMARY, \
     .uuid = BLE_UUID128_DECLARE(0x50, 0x4f, 0x3c, 0x2d, 0x1e, 0x6b, 0x3a, 0x9f, 0x2b, 0x4d, 0x1e, 0x7a, (nn), 0x00, 0x0b, 0x5c), \
     .characteristics = (struct ble_gatt_chr_def[]){CHRS(GATT_CHR) {0}}}
#define GATT_TABLE {GATT_SVC(APP_SVC, APP_CHRS), GATT_SVC(LDR_SVC, LDR_CHRS), {0}}
#define GATT_CHR_N (CHR_LDR_DATA + 1)

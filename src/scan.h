// BLE devices heard by this button (trackers, phones, headphones, other buttons' legacy adverts), and the
// scan reports that spread them through the network (design/trackers.md, design/locating.md).
// Each device this button hears gets a slot, 0-255: its index in this button's reports. The index stands for
// the address until the slot is reused, so a report entry is 2 bytes (index, value), and the address goes in a
// name record (9 bytes) only when the slot is taken, when its advert interval changes, and now and then after
// (for anyone who missed it).
// Each report period the button sends every device it has news of: heard (its loudest, and whether more than once),
// or missed: an advert was due (the button keeps each device's interval and when it last heard it) and the scan
// was listening all through its window, but it didn't come. A device with no entry had no news: nothing was due,
// or the scan was stopped when it was. Each item also says how much of the period the scan was listening, for the
// devices this button has no timing for (never heard, or not lately). However fast a device advertises, it's one
// entry per period.
// ble.c calls scan_seen from the host task for every advert heard; the game loop (mesh.c) calls the rest.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// What kind of device, from its advert (best effort; 0 until something says).
enum {
    SK_UNKNOWN = 0,
    SK_ITAG = 1,       // name "iTAG..." or service 0xFFE0
    SK_BUTTON = 2,     // a button's legacy advert (our service UUID)
    SK_APPLE = 3,      // manufacturer data, company 0x004C
    SK_SAMSUNG = 4,    // 0x0075
    SK_MICROSOFT = 5,  // 0x0006
    SK_GOOGLE = 6,     // 0x00E0, or Fast Pair / Nearby services (0xFE2C, 0xFE9F)
    SK_NAMED = 7,      // something else that gives a name
};

// Report item, as carried in a scan frame (and as kept in the relay ring):
//   u8 len (the bytes after it), u16 origin, u8 seq, u16 time (network ms / 100, low 16 bits: the end of the
//   period), u8 kind and names (bits 0-4 names, 5-7 the item's kind: SCAN_KIND_*), then by kind:
//   - SCAN_KIND_HITS (sent from 2026-12-10): u8 bits 0-6 listening (0-100 % of the period; only the scan's own
//     stops are known, not the radio's time on connection events and adverts), bit 7 the entries are a bitmap;
//     names as SCAN_KIND_HEARD's; then the entries: either a list to the end of u8 index, u8 value, or (bit 7) u8 nb,
//     u8[nb] bitmap of the indexes with news (bit k of byte j: index 8j + k), and a u8 value each in index order.
//     A value: bit 7 set: heard: bits 0-5 the loudest (scan_rssi_bin), bit 6 more than once; bit 7 clear: missed,
//     bits 0-6 how many due adverts didn't come while it was listening. Misses straight after a loud hit aren't
//     sent (they're errors, and say the interval may have changed);
//   - SCAN_KIND_HEARD (sent 2026-12-09 only): u8 listening (0-100 % of the period), names x (u8 index, u8 info:
//     bits 0-1 address type, 2-7 kind; u8[6] address; u8 advert interval: scan_iv_code), then entries to the end:
//     u8 index, u8 value (bits 2-7 the period's loudest, as scan_rssi_bin; bits 0-1 the adverts: 1, 2, 3-4, 5+);
//     every device heard in the period, none for one that wasn't;
//   - SCAN_KIND_DEVICES (before 2026-12-09; still taken from older buttons): names x (u8 index, u8 info,
//     u8[6] address), then entries: u8 index, u8 value (bits 0-6: -RSSI dBm, peak over 3 s; bit 7: more than one
//     advert; 0: gone), only what changed;
//   - SCAN_KIND_RANGES (ftm.c): no names; entries u16 node, u16 cm (0xFFFF: no answer), u8 spread (5 cm units).
#define SCAN_ITEM_MAX 100   // a whole item, len byte included
#define SCAN_ITEM_HDR 7     // len, origin, seq, time, names
#define SCAN_HEARD_HDR 8    // and the listening %
#define SCAN_NAME_LEN 8     // a name record in a SCAN_KIND_DEVICES item
#define SCAN_NAME2_LEN 9    // in a SCAN_KIND_HEARD item, and in names frames: with the interval
// Item kinds (byte 6, bits 5-7). Ranges (ftm.c) share the origin's sequence numbers, so they're passed on the same way.
#define SCAN_KIND_DEVICES 0
#define SCAN_KIND_RANGES 1
#define SCAN_KIND_HEARD 2
#define SCAN_KIND_HITS 3
#define SCAN_ITEM_KIND(item) ((item)[6] >> 5)
#define SCAN_ITEM_NAMES(item) ((item)[6] & 31)

// An advert interval as a byte: 0 not known yet, else 1 + round(ln(ms / 20) / ln(1.03)) (3 % steps from 20 ms;
// 255 is about 37 s). The page's inverse: 20 * 1.03^(code - 1).
uint8_t scan_iv_code(uint32_t ms);

// From ble.c's host task: an advert. button: it carries our service UUID.
void scan_seen(const uint8_t addr[6], uint8_t addr_type, int8_t rssi, const uint8_t *data, uint8_t len, bool button);

// The settings: scanning at all (ble.c is told separately), sending reports, how often.
void scan_config(bool scanning, bool report, uint32_t period_ms);

// Game loop: when a report period ends (the radio schedule's: ftm_span), builds this node's report items and hands
// each to emit. listening: the device scan is taking adverts now (ble_listening: not held for a Coded scan, a
// connect attempt or FTM). net: network ms (-1: not known yet).
typedef void (*scan_emit_fn)(const uint8_t *item, uint8_t n);
void scan_tick(uint32_t now, int64_t net, uint16_t me, bool allowed, bool listening, scan_emit_fn emit);

// The next sequence number for this button's items (any kind).
uint8_t scan_seq(void);
// Whether a button's legacy advert (node id: the address's low two bytes) has been heard within ms (true
// when not scanning: it can't tell).
bool scan_heard_node(uint16_t id, uint32_t within_ms);

// The scan log (slog.h): a second's readings (u8 nb, u8[nb] bitmap, a byte per slot heard: bits 2-7 the loudest RSSI
// as scan_rssi_bin, bits 0-1 the count), clearing them; and a slot's device record (when due; 0: none): u8 slot,
// u8 info, u8[6] address, u16 company, u8 name length, the name, u8 advert interval (scan_iv_code).
// RSSI bins: 2 dB from -10 to -49 (0-19: -10/-11 .. -48/-49), 1 dB from -50 to -86 (20-56), 2 dB from -87 to -100
// (57-63); stronger than -10 is bin 0, weaker than -100 bin 63.
uint8_t scan_rssi_bin(int rssi);
int scan_log_span(uint8_t *out, int max, uint32_t next_cut);  // the span before the cut; next_cut: local ms
void scan_log_cut(uint32_t cut);
// Debug trace over USB (serial "a1"/"a0"): lines "A <local us> <address> <type> <rssi>" for every advert,
// "S <local us> <kind 0 none 1 Coded 2 device> <device scan wanted> <held> <listening>" at every scan state change,
// "N <local us> <network ms>" each second, "D <n>" for n lost (the ring was full). Drained by the game loop.
void scan_trace(bool on);
void scan_trace_state(int kind, bool track, bool hold, bool listening);
void scan_trace_drain(int64_t net_ms);  // where the second going now ends (local ms; 0: none)
int scan_log_slot(uint32_t now, uint8_t *out);

// Another button's report item went through here: keep its names (for a page that asks for them).
void scan_take(const uint8_t *item, uint8_t n);

// Names known for list k (0: this button's own; 1 on: other buttons' that have been heard), from index
// *idx on: up to max records (SCAN_NAME2_LEN bytes each: index, info, address, interval) into out. Returns the count, and moves *idx past the last one
// looked at (256: done); -1 when there's no list k.
int scan_names(int k, uint16_t me, uint16_t *origin, int *idx, uint8_t *out, int max);

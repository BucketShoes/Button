// Ranging between nodes with Wi-Fi FTM (fine timing measurement), for the map (design/map.md).
// Nodes range each other in rounds at network times everyone knows, so nobody runs an AP for long:
//  - a full round every FTM_ROUND_MS (and when a page asks): every pair once. In node-id order, each node in
//    turn is the responder (its SoftAP up, FTM responder on) for a slot, and the nodes before it in the order
//    each range it in a session of their own, one after another;
//  - a mobile round every FTM_MOBILE_MS: each mobile node is the responder for a slot, and the others range it
//    (those that have heard its BLE advert lately).
// Wi-Fi is started only around this node's own sessions and slot, and the BLE device scan is held meanwhile.
// Results go out as range items (scan.h, SCAN_KIND_RANGES) through the same spreading as scan reports.
// Everything but the Wi-Fi event handler runs on the game loop (ftm_tick).
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "scan.h"

#define FTM_CHANNEL 11  // clear of BLE's advertising channels (37 at 2402, 38 at 2426, 39 at 2480 MHz)
#define FTM_HOME_CHANNEL FTM_CHANNEL  // the station's own channel between sessions

// Place modes (the place event, design/ble-protocol.md): where a node is, as the page set it.
enum { PLACE_FREE = 0, PLACE_LOCKED = 1, PLACE_MOBILE = 2 };
#define PLACE_HAS_POS 1  // flags: a position given (a lock, or a free node's last laid-out place)
#define PLACE_FTM 2      //        the node can range (FTM), with this SoftAP MAC
#define PLACE_XY 4       //        the position is x, y in cm east and north of the map's origin, which only the
                         //        phones know (design/map.md, "Where the map is"); without it (before 2026-12-09):
                         //        latitude and longitude, no longer used and dropped

void ftm_init(void);  // the Wi-Fi driver set up, not started: once the mesh has formed (mesh.c wifi_gate)
void ftm_stop(void);  // before deep sleep
void ftm_config(bool on);
bool ftm_enabled(void);  // ranging switched on in the settings (CONFIG_FTM)
void ftm_softap_mac(uint8_t mac[6]);
// What the node knows of the others (and itself), from their events.
void ftm_peer_place(uint16_t id, uint8_t mode, uint8_t flags, const uint8_t mac[6]);
void ftm_peer_power(uint16_t id, bool on);
void ftm_peer_links(uint16_t id, const uint16_t *ids, int n);  // its latest status's links
void ftm_self_mode(uint8_t mode);  // this node's own place mode (PLACE_*)
// Test rounds in place of the usual ones (debug, config.h CONFIG_FTM_TEST): every initiator asking at once, 1000, 300
// or 100 ms before the AP comes up or 20 ms after (600 for 1000 from 2026-12-14 15:45), with beacons every 100 TU
// (ftm.c plan_test).
// sta_kept: the station kept started while ranging is on (debug).
void ftm_test(bool on, bool sta_kept);
// A page asked for a full round at this network time.
void ftm_round_at(int64_t net_ms);
void ftm_tick(uint32_t now, int64_t net_ms, uint16_t me, bool allowed, scan_emit_fn emit);
// How long until ranging next needs ftm_tick (ms; -1: nothing planned): the game loop wakes then, so its turns keep
// time in auto-off too (which otherwise waits up to a second between passes: asks went out up to 0.9 s late). A
// result coming in, or the station starting, wakes the task given here (xTaskNotifyGive).
int32_t ftm_wake_in(int64_t net_ms);
void ftm_set_notify_task(void *task);
// Range items going through (anyone's): kept, latest per pair, for a page that asks.
void ftm_take(const uint8_t *item, uint8_t n);
// The ranges kept, from *pos on: up to max entries of 9 bytes (u16 from, u16 to, u16 cm, u8 spread, u16 age s).
// Returns the count; *pos past the end when done.
int ftm_ranges(int *pos, uint8_t *out, int max);

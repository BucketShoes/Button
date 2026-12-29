// Ranging between nodes with Wi-Fi FTM (fine timing measurement), for the map (design/map.md).
// Nodes range each other on a radio schedule on network time (ftm.c, sched_make): cycles of a mesh scan (Coded, for
// other nodes), then tracker scans (BLE, Wi-Fi stopped) each followed by a Wi-Fi window in which every node is an
// FTM responder and initiator at once, ranging each other in lockstep rounds (one way or both). Wi-Fi runs only in
// the windows, and the tracker scan is held for all of each window.
// Results go out as range items (scan.h, SCAN_KIND_RANGES) through the same spreading as scan reports.
// Everything but the Wi-Fi event handler runs on the game loop (ftm_tick).
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "scan.h"

// Place modes (the place event, design/ble-protocol.md): where a node is, as the page set it.
enum { PLACE_FREE = 0, PLACE_LOCKED = 1, PLACE_MOBILE = 2 };
#define PLACE_HAS_POS 1  // flags: a position given (a lock, or a free node's last laid-out place)
#define PLACE_FTM 2      //        the node can range (FTM), with this SoftAP MAC
#define PLACE_XY 4       //        the position is x, y in cm east and north of the map's origin, which only the
                         //        phones know (design/map.md, "Where the map is"); without it (before 2026-12-09):
                         //        latitude and longitude, no longer used and dropped

void ftm_setup_done(void);  // light sleep allowed again after ftm_init (it does this itself after the first window)
void ftm_init(void);  // the Wi-Fi driver set up, not started: once the mesh has formed (mesh.c wifi_gate)
void ftm_stop(void);  // before deep sleep
void ftm_config(bool on);
void ftm_tx_power(uint8_t qdbm);  // Wi-Fi transmit power, 0.25 dBm (config_t.wifi_tx_qdbm): from the next start
bool ftm_enabled(void);  // ranging switched on in the settings (CONFIG_FTM)
int ftm_fail_run(void);  // sessions this node started since its last range (a run of failures)
void ftm_softap_mac(uint8_t mac[6]);
// A status's ranging (STATUS flags bits 4-5, design/ble-protocol.md): 0 not stated (before 2026-12-24), 1 not
// ranging, 2 ranging, fixed (free or locked), 3 ranging, mobile.
enum { FTM_ST_NONE = 0, FTM_ST_NO = 1, FTM_ST_FIXED = 2, FTM_ST_MOBILE = 3 };
// What the node knows of every node (itself too), from the timeline's events: its SoftAP MAC (a place event), and
// its statuses' ranging with their network times (the network is every node with a ranging status no older than
// 30 min, shrinking only at multiples of 10 min: ftm.c).
void ftm_peer_place(uint16_t id, const uint8_t mac[6]);
void ftm_peer_status(uint16_t id, int64_t at, uint8_t ftm);
// A node's radio schedule settings (config_t version 11: the newest, by sched_ms then sched_by, is the network's,
// at once).
void ftm_sched_put(int64_t ms, uint16_t by, uint8_t dir, uint8_t phase, uint16_t period, uint8_t periods, uint8_t coded);
// The span (a tracker period, or the mesh scan when it has time of its own) that net is in, or the next one if net
// is in a window: its end, and *start its start (network ms). The scan log's records and the scan reports are these.
// With no schedule: periods of the network's period from each 2^24 ms epoch's start.
int64_t ftm_span(int64_t net, int64_t *start);
// The scan log's SYNC (slog.h): the schedule's 8 bytes, and a sum that changes when they do.
int ftm_sync(uint8_t *b);
uint16_t ftm_sched_sum(void);
void ftm_peer_offset(uint16_t id, int16_t cm);  // its FTM offset (config_t.ftm_offset_cm), from its settings event
void ftm_tick(uint32_t now, int64_t net_ms, uint16_t me, bool allowed, scan_emit_fn emit);
// How long until ranging next needs ftm_tick (ms; -1: nothing planned): the game loop wakes then, so the windows keep
// time in auto-off too (which otherwise waits up to a second between passes). A result coming in, or the station
// starting, wakes the task given here (xTaskNotifyGive).
int32_t ftm_wake_in(int64_t net_ms);
void ftm_set_notify_task(void *task);
// Range items going through (anyone's): kept, latest per pair, for a page that asks.
void ftm_take(const uint8_t *item, uint8_t n);
// The ranges kept, from *pos on: up to max entries of 9 bytes (u16 from, u16 to, u16 cm, u8 spread, u16 age s).
// Returns the count; *pos past the end when done.
int ftm_ranges(int *pos, uint8_t *out, int max);
// This node's own latest session to each node it has called (it the initiator), for the distance mode (main.c): the
// raw distance (cm, 0xFFFF: failed, or no report), how many of its FRM_COUNT (8) readings were valid (0 when failed),
// the target's FTM offset as known when it came in, and when (local ms). Returns the count.
typedef struct {
    uint16_t id, cm;
    uint8_t valid;
    int16_t off_cm;
    uint32_t at;
} ftm_own_t;
int ftm_own(ftm_own_t *out, int max);
uint32_t ftm_window_ended(void);  // local ms (esp_timer) the last ranging window ended; 0: none yet

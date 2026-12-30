// BLE (NimBLE): one GATT service the web page and other buttons talk to.
// Advertises on legacy 1M (Chrome can only connect through that) and Coded (range); phone links are
// then asked to switch to Coded PHY. Now and then it scans on Coded for other buttons and connects
// to them as central, so the buttons form a network (see mesh.c). Each central can read its own
// link (PHY, interval, RSSI).
// The NimBLE host runs in its own task; writes and network frames are queued for the game loop
// to pick up with ble_poll() / ble_poll_event(), and the game loop publishes state/config here.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define BLE_MSG_MAX 80  // (64 until 2026-12-24: config_t is 67 bytes from version 11)
#define BLE_FRAME_MAX 244  // ATT payload with a 247 MTU
// The network frame type (byte 1) of scan reports (mesh.c): lossy by design, so with the frame queue nearly
// full they're dropped on arrival, leaving the room for frames that mustn't be (events).
#define BLE_FRAME_TYPE_SCAN 7

typedef enum { BLE_MSG_COMMAND, BLE_MSG_CONFIG } ble_msg_kind_t;

typedef struct {
    uint8_t kind;  // ble_msg_kind_t
    uint8_t len;
    uint8_t data[BLE_MSG_MAX];
} ble_msg_t;

// Network link events for the mesh, in order per connection.
typedef enum {
    BLE_EV_UP,     // we are central and the peer's network characteristic is ready to use
    BLE_EV_FRAME,  // a network frame arrived (written by a central, or notified by a peripheral)
    BLE_EV_DOWN,   // disconnected
} ble_ev_kind_t;

typedef struct {
    uint8_t kind;  // ble_ev_kind_t
    uint8_t central;  // we are central on this link
    uint16_t conn;
    uint16_t len;
    uint8_t data[BLE_FRAME_MAX];
} ble_ev_t;

void ble_init(const char *name);
void ble_stop(void);  // host and controller down, before deep sleep
// The wake log characteristic's value: fn fills buf (up to max) when a central reads it.
void ble_set_wakes_reader(size_t (*fn)(uint8_t *buf, size_t max));
void ble_set_usb_reader(size_t (*fn)(uint8_t *buf, size_t max));  // characteristic 11: USB debug status
void ble_set_name(const char *name);
bool ble_poll(ble_msg_t *m);                       // non-blocking
void ble_publish_state(const void *p, size_t n);   // read value + notify subscribers
void ble_publish_config(const void *p, size_t n);  // read value + notify subscribers
int ble_connections(void);
int ble_phone_links(void);  // links whose hello said they're a page (a link not yet introduced counts as neither)
// NimBLE buffers (msys) free now, the fewest free and the advert reports since the last call, and the pool size.
int ble_acl_credits(void);
int ble_tx_inflight(void);
int ble_link_inflight(uint16_t conn);  // frames queued or in the controller on one link
void ble_set_stress(bool on);
bool ble_buf_starved(uint32_t now);
void ble_buf_stats(int *free_now, int *free_min, int *total, uint32_t *reports);
// This task gets a notification (xTaskNotifyGive) whenever a network event is queued.
void ble_set_notify_task(void *task);
// Scanning for BLE devices (trackers, phones; scan.c): a passive scan on 1M that runs whenever nothing
// else is using the scanner, while not slow (off). The Coded scans for buttons still come every 15 s or
// so, and take in 1M adverts too while scanning is on.
void ble_set_scan(bool on);
// Held (FTM ranging, ftm.c): the device scan stops, and no Coded scan starts, until released.
void ble_scan_hold(bool hold);
// The radio schedule (ftm.c) has a mesh scan: start the Coded scan for other nodes now. While this node is in a
// schedule, the scan's own timer starts none, except while it's solo (no mesh links) and for SCAN_EARLY_FOR_MS
// after (and after starting), when it runs every SCAN_EARLY_EVERY_MS so the mesh fills out quickly.
void ble_coded_scan_now(void);
void ble_coded_by_schedule(bool on);
void ble_mesh_solo(bool solo);  // (mesh.c, every pass: no mesh links)
// Looking for buttons or connecting to one (the Coded scan, or a connect attempt, is under way).
bool ble_finding(void);
// The device scan is listening on 1M (its own scan, or the Coded scan, which takes 1M adverts too while it's on).
bool ble_listening(void);
// The device scan's listening time in local ms a..b (esp_timer ms), from its own starts and stops as they happened
// (the last 32 kept); *known false if a is older than those.
uint32_t ble_listen_ms(uint32_t a, uint32_t b, bool *known);
bool ble_listened_all(uint32_t a, uint32_t b);  // listening all through a..b, as far as known (unknown: false)
void ble_set_slow(bool slow);  // true (powered off): legacy only, every 2-2.5 s, +6 dBm; no Coded adverts or scanning,
                               // so no button links; phone links asked for 400-500 ms. false: legacy 100 ms +
                               // Coded 500 ms, +9 dBm, phone links 30-50 ms (1M) or 80-100 ms (Coded)

// Network transport (for mesh.c, called from the game loop).
uint16_t ble_node_id(void);  // last two bytes of the BT MAC (as in "Button-XXXX"); 0 until the stack is up
bool ble_poll_event(ble_ev_t *e);
// 0 or a NimBLE error (BLE_HS_ENOMEM / BLE_HS_EBUSY: retry later). control: a small one-off frame (hello, heartbeat,
// event summary, mute) that may use the room the stream (events, reports, names, ranges, scan log) leaves.
int ble_send_frame(uint16_t conn, const uint8_t *p, size_t n, bool control);
size_t ble_frame_max(uint16_t conn);                            // largest frame worth sending on this link
uint32_t ble_conn_itvl_ms(uint16_t conn);                       // 0 if not connected
bool ble_link_quality(uint16_t conn, int8_t *rssi, uint8_t *phy);
// Link report, in each heartbeat on a button link (mesh.c), u16 little-endian: bits 0-1 our transmit PHY and coding
// (0 2M, 1 1M, 2 Coded S2, 3 Coded S8), bits 2-5 our TX power (-24 + 3 x n dBm, the nearest), bits 6-12 our filtered
// RSSI of the peer (0 unknown, else n - 121 dBm: -120 to +6), bit 13 we're mobile (the map's place mode), bits 14-15
// 0 (spare). ble_link_peer takes the peer's, so each end knows both directions instead of taking the link as
// symmetric.
#define BLE_LINK_REPORT_LEN 2
void ble_set_mobile(bool mobile);
// A page asks for its link fast (2M, else 1M) while it catches up or downloads, or back to Coded S8 (mesh.c
// F_LINKPHY). The browser can't ask for a PHY itself, so the button does, and the phone's controller agrees.
void ble_phone_fast(uint16_t conn, bool fast);
// The mesh setting (mesh.c mesh_set_mesh): off, the adverts leave out the "want mesh" flag, no mesh scans run, and
// no node is connected to (unless the reach function says so). The node itself runs as normal.
void ble_set_mesh(bool on);
// Asked at each node's advert (mesh.c): 0 nothing, 1 connect to this node whatever its advert's flag, 2 connect to
// every node, those whose advert has no "want mesh" flag first. id 0: is anything wanted at all (scans).
void ble_set_reach_fn(int (*fn)(uint16_t id));
// Turned on, or a new turn on to spread: scans one after another until the first connect, which needn't wait for the
// growth's pace, and nodes on hold after a failed try may be tried again.
void ble_reach_again(void);
void ble_ldr_status(void);  // the loader's being written (update.h): how it stands, to the page doing it
void ble_ldr_done(void);    // ... and it's over
uint16_t ble_link_node_id(uint16_t conn);  // the node id a link's peer address gives (0: not connected)  // this node's place mode is mobile (links to it move onto Coded as S8, not S2)
bool ble_link_report(uint16_t conn, uint8_t *out);
void ble_link_peer(uint16_t conn, const uint8_t *in);
void ble_drop(uint16_t conn);
// What is at the other end of a link, as its network hello says. Button links and phone links are
// run differently (parameters, and later PHY), so nothing is decided from who connected to whom.
enum { LINK_UNKNOWN = 0, LINK_BUTTON = 1, LINK_PHONE = 2 };
void ble_set_link_kind(uint16_t conn, int kind);

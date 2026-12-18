#include "ftm.h"
#include <stdlib.h>
#include <string.h>
#include "ble.h"
#include "slog.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_rom_sys.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "ftm";

// The schedule (design/map.md, "Ranging"): slots back to back on network time, from network time 0, each a Wi-Fi
// window, then SLOT_LISTEN_MS with Wi-Fi stopped for the BLE device scan. The BLE device scan is held for the whole
// window on every node in it, so the scan log's seconds (SLOG_SEC_MS, on network time) are each all scanning or all
// not. "Zero" below is a window's start on network time.
//
// In a window every node is an AP (hidden, FTM responder on) and a station at once, from zero to the window's end,
// and the nodes range each other in rounds, every pair both ways: the circle method on the node list, put in a fresh
// random order each window (seeded by the slot, so every node gets the same order without any messages). In a round
// each node initiates to its partner, responds, or (odd counts) sits it out.
//  - Channels: each node's AP is on a home channel, 1, 6 or 11 by its place in the order. A session to a responder on
//    another channel than the initiator's own AP is a single burst (IDF: "ASAP"), done about 35 ms after the call
//    when no frame is missed, 60-80 ms when some are. (A two-burst session, on the AP's own channel, was behind the
//    crashes of 2026-12-15/16: a report written after its session had ended.) So an initiator whose target shares its
//    home moves only its own AP, to the next home channel, just before calling (about 2 ms), and back home after.
//    Responders never move. Pairs on one channel in the same round share it by CSMA (2026-12-17: two pairs at once on
//    one channel ranged as well as one pair alone).
//  - Lockstep: each call at its round's planned time (FIRST_MS + round x ROUND_MS + CALL_MS after zero), or as soon
//    after as the session before it allows. A session not reported DEADLINE_MS after its call is ended, and its report
//    (status 6) waited for, up to ENDED_MS. After a session with no result, at least BAD_WAIT_MS before the next call:
//    every crash overnight came after one. A late call is still made, into the next round if need be...
//  - ... except to a node of this node's own kind (both fixed, or both mobile: those ranges are the least use to the
//    map), when even a normal session (NORMAL_MS) started now couldn't be done by the time its target has its next
//    round's session (the next round's call time), or, in the window's last round, by the window's end: that call
//    isn't made (a session never started, not one ended). The fresh order each window spreads which pairs that hits.
#define SLOT_LISTEN_MS 8000   // the BLE device scan between windows: 8000 hears a tracker advertising every 3500 ms twice
#define FIRST_MS 60           // the first round, after zero
#define ROUND_MS 100
#define CALL_MS 5             // a call, after its round's start
#define TAIL_MS 100           // a window: FIRST_MS, its rounds and this, rounded up to whole scan-log seconds (2-4
                              // nodes: 1000 ms)
#define DEADLINE_MS 85        // after the call: not reported by then, ended (IDF's own retry would take about 550 ms)
#define ENDED_MS 30           // an ended session's report waited for, up to this, before going on (calling the next
                              // at once spoilt it)
#define BAD_WAIT_MS 40        // after a session with no result (ended at the deadline, failed...), at least this
                              // before the next call
#define NORMAL_MS 40          // a session with every frame: reported 31-39 ms after the call
#define PARK_MS 3             // from moving this node's AP off its target's channel to the call
#define REPORT_WAIT_MS 10     // from ending a session still running at the window's end to stopping Wi-Fi
static const uint8_t HOME_CH[3] = {1, 6, 11};
// A test build (2026-12-18, the distance test; to come out again): does CSMA keep two sessions at once as good as one
// alone, at low RSSI (preamble detection) and high (energy), on one channel and on adjacent ones? Each window picks
// a channel c (1-10) at random from the slot, and the slots take turns: one session at a time (every pair both ways, a
// round each; APs on c or c + 1 by place parity); two at once with every AP on c; two at once with the APs on c or
// c + 1 by place parity, so a round's two sessions are on one channel or on adjacent ones as the places fall (about a
// third and two thirds). In all, about 33 % alone, 44 % sharing a channel, 22 % adjacent. An initiator whose target
// shares its AP's channel moves its AP 5-6 channels off.
// The window is long enough for one at a time (4 nodes: 2 s) either way, and only 1 s between windows
// (SLOT_LISTEN_TEST_MS: slots of 3 s; the BLE device scan was off for this test). The scan log's record has
// the kind (test bits 0-4: 0x10 alone, 0x11 with another session on the same channel, 0x12 on the adjacent one),
// the channel and the slot.
#define FTM_CSMA_TEST 0  // (off: the normal schedule; 1 for the distance test)
#define SLOT_LISTEN_TEST_MS 1000
#define START_LATE_MS 100     // a window this node comes to later than this after zero is sat out (woke late, the
                              // clock jumped, or it just started)
#define BEACON_TU 100         // the AP's beacon interval: IDF's least and default
#define FRM_COUNT 8           // FTM frames asked for per session: a single burst is 8
static uint8_t s_tx_qdbm = 34;  // (ftm_tx_power: the setting, config_t.wifi_tx_qdbm)
#define MAX_NODES 32
#define RANGES 256

#define NB_MAX 10
typedef struct {
    bool used, place, off;
    uint16_t id;
    uint8_t mode, flags, mac[6];
    uint8_t nn;
    uint16_t nb[NB_MAX];  // its working links, from its latest status
} peer_t;
static peer_t s_peer[MAX_NODES];

static bool s_inited, s_on;
static bool s_started, s_hold;
static volatile bool s_ready;  // the station has started (Wi-Fi event)
static uint16_t s_me;
static uint8_t s_self_mode;
static void *s_notify;  // the game loop's task: woken when a result comes in or the station starts (ftm_wake_in)

// The window this node is in (s_win 0: none). Times after zero are on this node's clock (esp_timer).
enum { SESS_NONE, SESS_WAIT, SESS_RUNNING };
static int64_t s_win, s_win_end, s_last_win;  // its zero and end (network ms); the last one started or sat out
static int64_t s_period;  // a slot (SLOT_LISTEN_MS, or SLOT_LISTEN_TEST_MS, + the window), with the node list as it last was
static uint64_t s_slot;   // the window's slot number (zero / s_period)
static uint32_t s_w0;     // local ms at zero
static uint16_t s_list_sum;  // the node list's sum, to log it when it changes
// This window's calls, in order: the target, its home channel, the planned time after zero, and whether it's this
// node's own kind.
static uint16_t s_order[MAX_NODES];
static uint8_t s_order_ch[MAX_NODES];
static int16_t s_order_at[MAX_NODES];
static bool s_order_own[MAX_NODES];
static int16_t s_order_by[MAX_NODES];  // an own-kind call: done by then (after zero), or not made
static int s_order_n, s_oi, s_tried;  // how many, the one now, how many called
static uint8_t s_home, s_ap_ch;       // this window's home channel, and the AP's channel now
static uint8_t s_order_with[MAX_NODES];  // (FTM_CSMA_TEST) 0 alone, 1 another session on its channel, 2 on the next
static uint8_t s_far;                    // (FTM_CSMA_TEST) where the AP goes when its target shares its channel
static uint8_t s_sess;                // the session (SESS_*) to s_order[s_oi]
static uint16_t s_resp;               // its target
static int s_call_ms;                 // when to call it, after zero
static int32_t s_call_at, s_res_at, s_ended_at;  // the call, the result, ending it, after zero (-1: not)
static uint8_t s_res_status;          // (0xFF: none)

// Results from the Wi-Fi event task.
typedef struct {
    uint8_t mac[6];
    uint8_t status;
    uint32_t cm;
    uint8_t spread;
    uint32_t rtt_raw, rtt_est;  // ns
    uint8_t frames, valid;
    int8_t rssi;
} res_t;
static res_t s_res[8];
static volatile uint8_t s_res_w, s_res_r;
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

typedef struct {
    uint16_t a, b, cm;
    uint8_t spread;
    uint32_t at;
} range_t;
static range_t s_rng[RANGES];

static uint32_t ms_now(void) { return (uint32_t)(esp_timer_get_time() / 1000); }
static inline void wr16(uint8_t *p, uint16_t v) { p[0] = v; p[1] = v >> 8; }
static inline uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }

// ---- Wi-Fi ----------------------------------------------------------------------------

static void on_wifi(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (id == WIFI_EVENT_STA_START) {
        esp_err_t err = esp_wifi_set_channel(s_ap_ch, WIFI_SECOND_CHAN_NONE);  // (the AP's: as it is in APSTA)
        if (err != ESP_OK) ESP_LOGW(TAG, "channel: %s", esp_err_to_name(err));
        s_ready = true;
        if (s_notify) xTaskNotifyGive((TaskHandle_t)s_notify);  // (the call may be waiting for it)
    } else if (id == WIFI_EVENT_STA_STOP) {
        s_ready = false;
    } else if (id == WIFI_EVENT_FTM_REPORT) {
        // Only what the event has: the readings stay with IDF until the game loop gets them (esp_wifi_ftm_get_report(),
        // which frees them), so this task isn't held up.
        const wifi_event_ftm_report_t *e = data;
        res_t r = {.status = (uint8_t)e->status, .cm = e->dist_est, .spread = 255, .rtt_raw = e->rtt_raw, .rtt_est = e->rtt_est,
                   .frames = e->ftm_report_num_entries > 32 ? 32 : e->ftm_report_num_entries};
        memcpy(r.mac, e->peer_mac, 6);
        taskENTER_CRITICAL(&s_mux);
        if ((uint8_t)(s_res_w - s_res_r) < 8) s_res[s_res_w++ % 8] = r;
        taskEXIT_CRITICAL(&s_mux);
        if (s_notify) xTaskNotifyGive((TaskHandle_t)s_notify);  // (the game loop takes it)
    }
}

static void wifi_stop(void);

void ftm_init(void)
{
    if (s_inited) return;
    esp_err_t err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "event loop: %s", esp_err_to_name(err));
        return;
    }
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    err = esp_wifi_init(&cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "wifi init: %s", esp_err_to_name(err));
        return;
    }
    esp_wifi_set_storage(WIFI_STORAGE_RAM);  // (IDF's default country, "01": channels 1-11, the 3 used here)
    esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi, NULL);
    s_inited = true;
    ESP_LOGI(TAG, "wifi ready (stopped)");
}

void ftm_stop(void)
{
    if (!s_inited) return;
    wifi_stop();
    s_win = 0;
    esp_event_handler_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi);
    esp_wifi_deinit();
    s_inited = false;
}

void ftm_softap_mac(uint8_t mac[6])
{
    if (esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP) != ESP_OK) memset(mac, 0, 6);
}

// ---- the others ---------------------------------------------------------------------

static peer_t *peer_get(uint16_t id, bool create)
{
    peer_t *free_p = NULL;
    for (int k = 0; k < MAX_NODES; k++) {
        if (s_peer[k].used && s_peer[k].id == id) return &s_peer[k];
        if (!s_peer[k].used && !free_p) free_p = &s_peer[k];
    }
    if (!create || !free_p) return NULL;
    memset(free_p, 0, sizeof *free_p);
    free_p->used = true;
    free_p->id = id;
    return free_p;
}

void ftm_peer_place(uint16_t id, uint8_t mode, uint8_t flags, const uint8_t mac[6])
{
    peer_t *p = peer_get(id, true);
    if (!p) return;
    p->place = true;
    p->mode = mode;
    p->flags = flags;
    memcpy(p->mac, mac, 6);
}

void ftm_peer_power(uint16_t id, bool on)
{
    peer_t *p = peer_get(id, true);
    if (p) p->off = !on;
}

void ftm_self_mode(uint8_t mode) { s_self_mode = mode; }

void ftm_peer_links(uint16_t id, const uint16_t *ids, int n)
{
    peer_t *p = peer_get(id, true);
    if (!p) return;
    p->nn = (uint8_t)(n > NB_MAX ? NB_MAX : n);
    memcpy(p->nb, ids, p->nn * sizeof ids[0]);
}

// In the network now, as every node can tell from the same events: another node that isn't off lists it
// among its links. (A node from an old log that nobody links to any more is left out.)
static bool linked_by_other(uint16_t id)
{
    for (int k = 0; k < MAX_NODES; k++) {
        const peer_t *y = &s_peer[k];
        if (!y->used || y->off || y->id == id) continue;
        for (int j = 0; j < y->nn; j++)
            if (y->nb[j] == id) return true;
    }
    return false;
}

void ftm_tx_power(uint8_t qdbm) { s_tx_qdbm = qdbm; }

void ftm_config(bool on)
{
    if (on != s_on) ESP_LOGI(TAG, "ranging %s", on ? "on" : "off");
    s_on = on;
}

bool ftm_enabled(void) { return s_on; }

// ---- ranges kept ----------------------------------------------------------------------

static void range_put(uint16_t a, uint16_t b, uint16_t cm, uint8_t spread)
{
    range_t *r = NULL, *old = &s_rng[0];
    for (int k = 0; k < RANGES && !r; k++) {
        if (s_rng[k].a == a && s_rng[k].b == b) r = &s_rng[k];
        else if ((int32_t)(s_rng[k].at - old->at) < 0 || !s_rng[k].a) old = &s_rng[k];
    }
    if (!r) r = old;
    r->a = a, r->b = b, r->cm = cm, r->spread = spread, r->at = ms_now() | 1;
}

void ftm_take(const uint8_t *item, uint8_t n)
{
    if (n < SCAN_ITEM_HDR || SCAN_ITEM_KIND(item) != SCAN_KIND_RANGES) return;
    uint16_t from = rd16(item + 1);
    for (const uint8_t *p = item + SCAN_ITEM_HDR; p + 5 <= item + n; p += 5) range_put(from, rd16(p), rd16(p + 2), p[4]);
}

int ftm_ranges(int *pos, uint8_t *out, int max)
{
    int got = 0;
    uint32_t now = ms_now();
    for (; *pos < RANGES && got < max; (*pos)++) {
        const range_t *r = &s_rng[*pos];
        if (!r->a) continue;
        uint8_t *p = out + got * 9;
        uint32_t age = (now - r->at) / 1000;
        wr16(p, r->a);
        wr16(p + 2, r->b);
        wr16(p + 4, r->cm);
        p[6] = r->spread;
        wr16(p + 7, (uint16_t)(age > 65535 ? 65535 : age));
        got++;
    }
    return got;
}

// ---- the schedule ------------------------------------------------------------------------

// Every node whose place event says it can range, not known to be off, and that another node lists among its links
// (and this node, if ranging is on here), in id order.
// Known limit: every node must work this out alike, but it comes from each node's own copy of the events. A node
// missing a PLACE, POWER or STATUS event (an event-list hole: design/notes/event-gap-2026-12-14.md) can count a
// different n, so a different slot length, and its windows don't line up with the others' until a snapshot puts
// it right (up to 30 min). To fix with the hole check (design/plans.md, "network formats review").
static int node_list(uint16_t *ids)
{
    int n = 0;
    for (int k = 0; k < MAX_NODES; k++) {
        const peer_t *p = &s_peer[k];
        if (!p->used || !p->place || !(p->flags & PLACE_FTM) || p->id == s_me) continue;
        if (p->off || !linked_by_other(p->id)) continue;
        if (n < MAX_NODES - 1) ids[n++] = p->id;
    }
    if (s_on) ids[n++] = s_me;  // (this node from what it knows of itself, not from its events)
    for (int a = 1; a < n; a++)
        for (int b = a; b > 0 && ids[b - 1] > ids[b]; b--) {
            uint16_t t = ids[b];
            ids[b] = ids[b - 1];
            ids[b - 1] = t;
        }
    return n;
}

// A window with n nodes: FIRST_MS, 2 (n - 1) rounds (n odd: as n + 1) and TAIL_MS, in whole scan-log seconds.
static int64_t window_ms(int n)
{
    int m = n + (n & 1);
    int64_t w = FIRST_MS + (int64_t)(n >= 2 ? 2 * (m - 1) * (FTM_CSMA_TEST ? m / 2 : 1) : 0) * ROUND_MS + TAIL_MS;
    return (w + SLOG_SEC_MS - 1) / SLOG_SEC_MS * SLOG_SEC_MS;
}

// Mobile, or fixed (free or locked): its place event's mode (this node: its own).
static bool is_mobile(uint16_t id)
{
    if (id == s_me) return s_self_mode == PLACE_MOBILE;
    const peer_t *p = peer_get(id, false);
    return p && p->mode == PLACE_MOBILE;
}

static void wifi_start(void)
{
    s_ready = false;
    esp_wifi_set_mode(WIFI_MODE_APSTA);
    wifi_config_t c = {0};
    int n = snprintf((char *)c.ap.ssid, sizeof c.ap.ssid, "btn-%04X", s_me);
    c.ap.ssid_len = (uint8_t)n;
    c.ap.channel = s_ap_ch;
    c.ap.authmode = WIFI_AUTH_OPEN;
    c.ap.ssid_hidden = 1;
    c.ap.max_connection = 1;
    c.ap.beacon_interval = BEACON_TU;
    c.ap.ftm_responder = true;
    esp_err_t err = esp_wifi_set_config(WIFI_IF_AP, &c);
    if (err != ESP_OK) ESP_LOGW(TAG, "ap config: %s", esp_err_to_name(err));
    esp_rom_delay_us(esp_random() % 1000);  // (sub-ms: starts on ms ticks could line up exactly)
    err = esp_wifi_start();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "wifi start: %s", esp_err_to_name(err));
        return;
    }
    // The setting (default 8.5 dBm; Wi-Fi's own default is about +20 dBm), in 0.25 dBm: the station and the AP alike.
    err = esp_wifi_set_max_tx_power((int8_t)s_tx_qdbm);
    if (err != ESP_OK) ESP_LOGW(TAG, "wifi power: %s", esp_err_to_name(err));
    static uint8_t logged = 0xFF;  // (what IDF took, once a setting)
    if (logged != s_tx_qdbm) {
        int8_t got = -1;
        esp_wifi_get_max_tx_power(&got);
        ESP_LOGI(TAG, "wifi power: %d.%02d dBm set, IDF has %d.%02d dBm", s_tx_qdbm / 4, s_tx_qdbm % 4 * 25, got / 4,
                 got % 4 * 25);
        logged = s_tx_qdbm;
    }
    s_started = true;
}

static void wifi_stop(void)
{
    if (!s_started) return;
    esp_wifi_stop();
    s_started = false;
    s_ready = false;
}

static void ap_channel(uint8_t ch)
{
    wifi_config_t c;
    esp_wifi_get_config(WIFI_IF_AP, &c);
    c.ap.channel = ch;
    esp_err_t err = esp_wifi_set_config(WIFI_IF_AP, &c);
    if (err != ESP_OK) ESP_LOGW(TAG, "AP to channel %u: %s", ch, esp_err_to_name(err));
    s_ap_ch = ch;
}

static void hold_scan(bool on)
{
    if (on == s_hold) return;
    s_hold = on;
    ble_scan_hold(on);
}

static int32_t since_w0(uint32_t local) { return (int32_t)(local - s_w0); }

// The scan log's record of a session (slog_ftm_t.test): a round-robin window's session, its place in the order.
static uint8_t slog_code(void)
{
    if (FTM_CSMA_TEST) return (uint8_t)(0x10 | s_order_with[s_oi & (MAX_NODES - 1)] | (s_oi & 7) << 5);
    return (uint8_t)(0x1F | (s_oi & 7) << 5);
}

static void win_start(int64_t zero, int64_t net, uint64_t slot, int n, const uint16_t *ids)
{
    s_win = s_last_win = zero;
    s_win_end = zero + window_ms(n);
    s_slot = slot;
    s_w0 = ms_now() - (uint32_t)(net - zero);  // (zero, on the local clock)
    hold_scan(true);
    uint16_t pl[MAX_NODES];  // (the order: a shuffle by xorshift from the slot, the same on every node)
    memcpy(pl, ids, sizeof pl[0] * n);
    uint32_t x = (uint32_t)(slot ^ slot >> 32);  // (murmur3's finaliser first: xorshift alone from consecutive
    x ^= x >> 16;                                 //  slots repeated the last order half as often again as chance)
    x *= 0x85ebca6bu;
    x ^= x >> 13;
    x *= 0xc2b2ae35u;
    x ^= x >> 16;
    for (int k = n - 1; k > 0; k--) {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        int j = (int)(x % (uint32_t)(k + 1));
        uint16_t t = pl[k];
        pl[k] = pl[j];
        pl[j] = t;
    }
    int me = 0;
    for (int k = 0; k < n; k++)
        if (pl[k] == s_me) me = k;
    bool mob = is_mobile(s_me);
    s_home = s_ap_ch = HOME_CH[me % 3];
    uint8_t tc = 0, split = 1;  // (FTM_CSMA_TEST: the window's channel; whether the APs are on c and c + 1)
    bool alone = false;
    if (FTM_CSMA_TEST) {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        tc = (uint8_t)(1 + x % 10);
        alone = slot % 3 == 0;
        split = slot % 3 == 1 ? 0 : 1;
        s_home = s_ap_ch = (uint8_t)(tc + (me & split));
        s_far = (uint8_t)(tc <= 5 ? tc + 6 : tc - 5);
    }
    // The circle method: place m-1 (n odd: a dummy, whose partner sits the round out) fixed, the rest turning; every
    // pair once in m-1 rounds, then again with the roles swapped.
    int m = n + (n & 1);
    s_order_n = 0;
    for (int st = 0; st < 2 * (m - 1); st++) {
        int pass = st / (m - 1), r = st % (m - 1);
        for (int i = 0; i < m / 2; i++) {
            int a = i == 0 ? m - 1 : (r + i) % (m - 1);
            int b = i == 0 ? r : (r - i + (m - 1)) % (m - 1);
            int ini = pass == 0 ? a : b, res = pass == 0 ? b : a;
            if (ini != me || res >= n || s_order_n >= MAX_NODES) continue;
            s_order[s_order_n] = pl[res];
            s_order_ch[s_order_n] = FTM_CSMA_TEST ? (uint8_t)(tc + (res & split)) : HOME_CH[res % 3];
            int rd = st, last = 2 * (m - 1) - 1;  // (its round; FTM_CSMA_TEST one at a time: a round per pair)
            if (FTM_CSMA_TEST && alone) rd = st * (m / 2) + i, last = 2 * (m - 1) * (m / 2) - 1;
            s_order_at[s_order_n] = (int16_t)(FIRST_MS + rd * ROUND_MS + CALL_MS);
            s_order_by[s_order_n] = (int16_t)(rd == last ? window_ms(n) : FIRST_MS + (rd + 1) * ROUND_MS + CALL_MS);
            s_order_with[s_order_n] = 0;
            if (FTM_CSMA_TEST && !alone)  // (the round's other sessions: their responders' channels)
                for (int i2 = 0; i2 < m / 2; i2++) {
                    int a2 = i2 == 0 ? m - 1 : (r + i2) % (m - 1);
                    int b2 = i2 == 0 ? r : (r - i2 + (m - 1)) % (m - 1);
                    int res2 = pass == 0 ? b2 : a2;
                    if (i2 == i || a2 >= n || b2 >= n) continue;
                    uint8_t ch2 = (uint8_t)(tc + (res2 & split));
                    if (ch2 == s_order_ch[s_order_n]) s_order_with[s_order_n] = 1;
                    else if (!s_order_with[s_order_n]) s_order_with[s_order_n] = 2;
                }
            s_order_own[s_order_n++] = is_mobile(pl[res]) == mob;
        }
    }
    char places[MAX_NODES * 5 + 1] = "", calls[MAX_NODES * 22 + 1] = "";
    for (int k = 0; k < n; k++) snprintf(places + 5 * k, 6, " %04X", pl[k]);
    int o = 0;
    for (int k = 0; k < s_order_n && o < (int)sizeof calls - 22; k++)
        o += snprintf(calls + o, sizeof calls - o, " %04X@%d/ch%u%s%s", s_order[k], s_order_at[k], s_order_ch[k],
                      s_order_own[k] ? "/own" : "",
                      !FTM_CSMA_TEST ? "" : s_order_with[k] == 1 ? "/same" : s_order_with[k] == 2 ? "/adj" : "/alone");
    ESP_LOGI(TAG, "slot %llu at net %lld: places%s; home %u%s; calls:%s", (unsigned long long)slot, (long long)zero,
             places, s_home, !FTM_CSMA_TEST ? "" : alone ? " (test: one at a time)" : " (test: at once)",
             o ? calls : " none");
    s_oi = s_tried = 0;
    s_call_at = s_res_at = s_ended_at = -1;
    s_res_status = 0xFF;
    s_resp = s_order_n ? s_order[0] : 0;
    s_call_ms = s_order_n ? s_order_at[0] : 0;
    wifi_start();
    s_sess = s_order_n ? SESS_WAIT : SESS_NONE;
}

// On to call k (after a session with no result: not before BAD_WAIT_MS from now).
static void next_from(int k, bool bad)
{
    s_oi = k;
    if (s_oi >= s_order_n) {
        s_sess = SESS_NONE;
        return;
    }
    s_resp = s_order[s_oi];
    s_call_ms = s_order_at[s_oi];
    int32_t now = since_w0(ms_now());
    if (bad && s_call_ms < now + BAD_WAIT_MS) s_call_ms = now + BAD_WAIT_MS;
    s_sess = SESS_WAIT;
}

// The session to s_resp is over (a report, an ended one's wait run out, or a failed start): its line, the AP back
// home, and on to the next.
static void sess_done(void)
{
    ESP_LOGI(TAG, "slot %llu #%d range to %04X: called at %ld ms (planned %d), result at %ld ms (status %d)",
             (unsigned long long)s_slot, s_oi + 1, s_resp, (long)s_call_at, s_order_at[s_oi], (long)s_res_at,
             s_res_status == 0xFF ? -1 : s_res_status);
    bool bad = s_res_status != FTM_STATUS_SUCCESS;
    if (s_ap_ch != s_home) ap_channel(s_home);
    s_call_at = s_res_at = s_ended_at = -1;
    s_res_status = 0xFF;
    next_from(s_oi + 1, bad);
}

// A session past its deadline ended; an ended one's report not in by ENDED_MS given up on.
static void deadline_tick(int64_t net_ms)
{
    if (s_sess != SESS_RUNNING || s_call_at < 0) return;
    if (s_ended_at < 0 && net_ms >= s_win + s_call_at + DEADLINE_MS) {
        esp_wifi_ftm_end_session();
        s_ended_at = (int32_t)(net_ms - s_win);
        ESP_LOGI(TAG, "slot %llu #%d to %04X ended at its deadline", (unsigned long long)s_slot, s_oi + 1, s_resp);
    }
    if (s_ended_at >= 0 && net_ms >= s_win + s_ended_at + ENDED_MS) {
        ESP_LOGW(TAG, "slot %llu #%d to %04X: no report %d ms after ending it", (unsigned long long)s_slot, s_oi + 1,
                 s_resp, ENDED_MS);
        sess_done();
    }
}

static void win_end(void)
{
    if (s_sess == SESS_RUNNING) {
        esp_wifi_ftm_end_session();
        slog_ftm_t lr = {.peer = s_resp, .status = 0xFE, .cm = 0xFFFF, .spread = 255,
                         .ms = (uint16_t)(ms_now() - s_w0 - (uint32_t)s_call_at), .test = slog_code(),
                         .ch = s_order_ch[s_oi], .slot = (uint32_t)s_slot};
        slog_ftm(&lr);
        ESP_LOGI(TAG, "slot %llu #%d to %04X cut off at the window's end", (unsigned long long)s_slot, s_oi + 1, s_resp);
        vTaskDelay(pdMS_TO_TICKS(REPORT_WAIT_MS));  // (before Wi-Fi stops)
    }
    wifi_stop();
    hold_scan(false);
    ESP_LOGI(TAG, "slot %llu: %d of %d called, stopped at %ld ms", (unsigned long long)s_slot, s_tried, s_order_n,
             (long)since_w0(ms_now()));
    s_win = 0;
    s_sess = SESS_NONE;
}

// Its call time has come (and the station has started).
static void call(void)
{
    int32_t now = since_w0(ms_now());
    while (s_sess == SESS_WAIT && s_order_own[s_oi] && now + NORMAL_MS > s_order_by[s_oi]) {
        ESP_LOGI(TAG, "slot %llu #%d to %04X skipped: its own kind, at %ld ms (planned %d), couldn't be done by %d ms",
                 (unsigned long long)s_slot, s_oi + 1, s_resp, (long)now, s_order_at[s_oi], s_order_by[s_oi]);
        next_from(s_oi + 1, false);
    }
    if (s_sess != SESS_WAIT || now < s_call_ms) {  // (none left, or the next one's later: home meanwhile, as this
        if (s_ap_ch != s_home) ap_channel(s_home);  //  node may respond before then)
        return;
    }
    uint8_t want = s_home;  // (the target shares this node's home: off it, to the next home, for a single burst)
    if (FTM_CSMA_TEST) {
        if (s_order_ch[s_oi] == s_home) want = s_far;
    } else if (s_order_ch[s_oi] == s_home) {
        int h = 0;
        while (h < 2 && HOME_CH[h] != s_home) h++;
        want = HOME_CH[(h + 1) % 3];
    }
    if (s_ap_ch != want) {
        ap_channel(want);
        s_call_ms = since_w0(ms_now()) + PARK_MS;  // (the move takes about 2 ms; called on a later pass)
        return;
    }
    const peer_t *p = peer_get(s_resp, false);
    if (!p) {
        sess_done();
        return;
    }
    wifi_ftm_initiator_cfg_t c = {.channel = s_order_ch[s_oi], .frm_count = FRM_COUNT, .burst_period = 0,
                                  .use_get_report_api = true};
    memcpy(c.resp_mac, p->mac, 6);
    esp_rom_delay_us(esp_random() % 1000);  // (sub-ms: calls on ms ticks could line up exactly)
    esp_err_t err = esp_wifi_ftm_initiate_session(&c);
    s_call_at = since_w0(ms_now());
    s_tried++;
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "range to %04X: start: %s", s_resp, esp_err_to_name(err));
        sess_done();
    } else s_sess = SESS_RUNNING;
}

static uint16_t peer_of_mac(const uint8_t mac[6])
{
    for (int k = 0; k < MAX_NODES; k++)
        if (s_peer[k].used && memcmp(s_peer[k].mac, mac, 6) == 0) return s_peer[k].id;
    return 0;
}

// The report's readings (esp_wifi_ftm_get_report(), which frees IDF's copy): how many valid, their average RSSI, and
// the spread of the round trips (half their range, as a distance: how much to trust it).
static void get_report_now(res_t *r)
{
    static wifi_ftm_report_entry_t ent[32];  // (the game loop only)
    uint8_t n = r->frames;
    if (!n) {
        esp_wifi_ftm_get_report(NULL, 0);  // (frees it)
        return;
    }
    if (esp_wifi_ftm_get_report(ent, n) != ESP_OK) return;
    uint32_t lo = UINT32_MAX, hi = 0;
    int rs = 0;
    for (int k = 0; k < n; k++) {
        if (ent[k].rtt == UINT32_MAX) continue;
        r->valid++;
        rs += ent[k].rssi;
        if (ent[k].rtt < lo) lo = ent[k].rtt;
        if (ent[k].rtt > hi) hi = ent[k].rtt;
    }
    if (hi >= lo) {  // (rtt in ps; one way, half the range: (hi - lo) / 2 / 2 x 0.03 cm/ps, in 5 cm units)
        uint32_t cm = (hi - lo) * 3 / 400;
        r->spread = (uint8_t)(cm / 5 > 254 ? 254 : cm / 5);
    }
    if (r->valid) r->rssi = (int8_t)(rs / r->valid);
}

// Results in, out as one range item (and kept).
static void drain(int64_t net_ms, scan_emit_fn emit)
{
    uint8_t b[SCAN_ITEM_MAX];
    int n = SCAN_ITEM_HDR;
    while (s_res_r != s_res_w && n + 5 <= SCAN_ITEM_MAX) {
        res_t r;
        taskENTER_CRITICAL(&s_mux);
        r = s_res[s_res_r % 8];
        taskEXIT_CRITICAL(&s_mux);
        s_res_r++;
        get_report_now(&r);
        uint16_t peer = peer_of_mac(r.mac);
        uint32_t took = 0;
        uint8_t code = slog_code();
        bool ours = s_win && s_sess == SESS_RUNNING && peer == s_resp;
        if (ours) {
            s_res_at = since_w0(ms_now());
            s_res_status = r.status;
            took = (uint32_t)(s_res_at - s_call_at);
        }
        if (peer) {
            slog_ftm_t lr = {.peer = peer, .status = r.status, .cm = (uint16_t)(r.cm > 0xFFFF ? 0xFFFF : r.cm),
                             .rtt_raw = (uint16_t)(r.rtt_raw > 0xFFFF ? 0xFFFF : r.rtt_raw),
                             .rtt_est = (uint16_t)(r.rtt_est > 0xFFFF ? 0xFFFF : r.rtt_est), .frames = r.frames,
                             .valid = r.valid, .rssi = r.rssi, .spread = r.spread,
                             .ms = (uint16_t)(took > 0xFFFF ? 0xFFFF : took), .test = code,
                             .ch = ours ? s_order_ch[s_oi] : 0, .slot = (uint32_t)s_slot};
            slog_ftm(&lr);
            uint16_t cm = r.status == FTM_STATUS_SUCCESS ? (uint16_t)(r.cm > 0xFFFE ? 0xFFFE : r.cm) : 0xFFFF;
            if (cm == 0xFFFF) ESP_LOGI(TAG, "range to %04X: failed (%d)", peer, r.status);
            else ESP_LOGI(TAG, "range to %04X: %u cm (spread %u cm), %u of %u readings valid, RSSI %d dBm", peer, cm,
                          r.spread * 5u, r.valid, r.frames, r.rssi);
            range_put(s_me, peer, cm, r.spread);
            wr16(b + n, peer);
            wr16(b + n + 2, cm);
            b[n + 4] = r.spread;
            n += 5;
        }
        if (ours) sess_done();  // (after its record: code is this session's place)
    }
    if (n == SCAN_ITEM_HDR || !emit) return;
    b[0] = (uint8_t)(n - 1);
    wr16(b + 1, s_me);
    b[3] = scan_seq();
    wr16(b + 4, (uint16_t)(net_ms / 100));
    b[6] = SCAN_KIND_RANGES << 5;
    emit(b, (uint8_t)n);
}

void ftm_set_notify_task(void *task) { s_notify = task; }

// (diagnostics for a slot sat out: when the game loop last asked, and what it was told, on network time)
static int64_t s_asked_at = -1, s_asked_for = -1, s_ticked_at = -1;

int32_t ftm_wake_in(int64_t net_ms)
{
    if (!s_inited || !s_on || !s_period) return -1;
    s_asked_at = net_ms;
    int64_t t;
    if (!s_win) {
        // The next zero, or now if this slot's hasn't been taken yet: the clock can pass zero between the pass
        // that looked and this question (the loop then slept a whole slot, until a BLE frame woke it, and sat out).
        t = (net_ms / s_period) * s_period;
        if (t == s_last_win || net_ms - t >= START_LATE_MS) t += s_period;
    } else if (s_sess == SESS_WAIT && (net_ms < s_win + s_call_ms || s_ready)) {
        t = s_win + s_call_ms;  // (past it and ready: now; not ready: STA_START wakes the loop)
    } else {
        t = s_win_end;
    }
    if (s_win && s_sess == SESS_RUNNING && s_call_at >= 0) {  // (its deadline, or the end of an ended one's wait)
        int64_t d = s_ended_at >= 0 ? s_win + s_ended_at + ENDED_MS : s_win + s_call_at + DEADLINE_MS;
        if (d < t) t = d;
    }
    int64_t d = t - net_ms;
    s_asked_for = t;
    return d < 1 ? 1 : d > INT32_MAX ? INT32_MAX : (int32_t)d;
}

void ftm_tick(uint32_t now, int64_t net_ms, uint16_t me, bool allowed, scan_emit_fn emit)
{
    (void)now;
    s_me = me;
    if (!s_inited || !s_on || !allowed || !me || net_ms < 0) {
        if (s_win) win_end();
        if (s_started) {
            ESP_LOGI(TAG, "ranging stopped");
            wifi_stop();
        }
        hold_scan(false);
        s_period = 0;
        return;
    }
    drain(net_ms, emit);
    if (s_win && net_ms >= s_win_end) win_end();
    uint16_t ids[MAX_NODES];
    int n = node_list(ids);
    uint16_t sum = (uint16_t)n;
    for (int k = 0; k < n; k++) sum = (uint16_t)(sum * 31 + ids[k]);
    s_period = (FTM_CSMA_TEST ? SLOT_LISTEN_TEST_MS : SLOT_LISTEN_MS) + window_ms(n);
    if (sum != s_list_sum) {
        s_list_sum = sum;
        char who[MAX_NODES * 5 + 1] = "";
        for (int k = 0; k < n && k < MAX_NODES; k++) snprintf(who + 5 * k, 6, " %04X", ids[k]);
        ESP_LOGI(TAG, "nodes: %d (%s), slots of %lld ms, windows of %lld ms", n, n ? who + 1 : "none",
                 (long long)s_period, (long long)window_ms(n));
    }
    if (!s_win) {
        uint64_t slot = (uint64_t)(net_ms / s_period);
        int64_t zero = (int64_t)slot * s_period;
        bool in = false;
        for (int k = 0; k < n; k++) in |= ids[k] == s_me;
        if (zero != s_last_win && !(in && n >= 2)) s_last_win = zero;  // not in this one (ftm_wake_in: no early wake)
        if (zero != s_last_win && net_ms < zero + window_ms(n)) {
            if (net_ms - zero > START_LATE_MS) {
                s_last_win = zero;
                ESP_LOGW(TAG, "slot %llu at net %lld: sat out, %lld ms late (last pass at %lld ms, the loop last asked at %lld ms "
                         "and was told %lld ms; all from zero)", (unsigned long long)slot, (long long)zero,
                         (long long)(net_ms - zero), (long long)(s_ticked_at - zero), (long long)(s_asked_at - zero),
                         (long long)(s_asked_for - zero));
            } else {
                win_start(zero, net_ms, slot, n, ids);
            }
        }
    }
    if (s_win) deadline_tick(net_ms);
    if (s_win && s_sess == SESS_WAIT && net_ms >= s_win + s_call_ms && s_ready) call();
    s_ticked_at = net_ms;
}

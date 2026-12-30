#include "ftm.h"
#include <stdlib.h>
#include <string.h>
#include "ble.h"
#include "slog.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_pm.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_rom_sys.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "ftm";

// The schedule (design/map.md, "Radio schedule"; sched_make below): cycles on network time of a mesh scan, then
// slots of the tracker scan with Wi-Fi stopped and a Wi-Fi window. The tracker scan is held for the whole window on
// every node in it; the scan log's spans and the scan reports are the tracker scan's periods (ftm_span). "Zero" below is a window's start on network time.
//
// In a window every node is an AP (hidden, FTM responder on) and a station at once, from zero to the window's end,
// and the nodes range each other in rounds, every pair both ways (or one way: see win_start): the circle method on the node list, put in a fresh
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
#define FIRST_MS 60           // the first round, after zero
#define ROUND_MS 100
#define CALL_MS 5             // a call, after its round's start
#define TAIL_MS 100           // a window: FIRST_MS, its rounds and this (until 2026-12-23 rounded up to whole seconds)
#define DEADLINE_MS 85        // after the call: not reported by then, ended (IDF's own retry would take about 550 ms)
#define ENDED_MS 30           // an ended session's report waited for, up to this, before going on (calling the next
                              // at once spoilt it)
#define BAD_WAIT_MS 40        // after a session with no result (ended at the deadline, failed...), at least this
                              // before the next call
#define NORMAL_MS 40          // a session with every frame: reported 31-39 ms after the call
#define PARK_MS 3             // from moving this node's AP off its target's channel to the call
#define REPORT_WAIT_MS 10     // from ending a session still running at the window's end to stopping Wi-Fi
static const uint8_t HOME_CH[3] = {1, 6, 11};
#define START_LATE_MS 100     // a window this node comes to later than this after zero is sat out (woke late, the
                              // clock jumped, or it just started)
#define BEACON_TU 100         // the AP's beacon interval: IDF's least and default
#define FRM_COUNT 8           // FTM frames asked for per session: a single burst is 8
static uint8_t s_tx_qdbm = 34;  // (ftm_tx_power: the setting, config_t.wifi_tx_qdbm)
#define MAX_NODES 32
#define RANGES 256

// What a node knows of each node (itself too) for the schedule, from the timeline's events: its status's ranging
// (ftm.h FTM_ST_*) and when, and its SoftAP MAC from a place event (it never changes).
typedef struct {
    bool used;
    uint16_t id;
    bool has_mac;
    uint8_t mac[6];
    int16_t off_cm;       // its FTM offset, from its latest settings (config_t.ftm_offset_cm)
    uint8_t ftm;          // its latest status's ranging (FTM_ST_*)
    int64_t st_at;        // that status's network time (0: none)
    int64_t part_at;      // its latest status saying it ranges (FTM_ST_FIXED or MOBILE), network ms (0: none)
} peer_t;
static peer_t s_peer[MAX_NODES];

static bool s_inited, s_on;
static int s_fail_run;  // sessions this node started since its last range
static bool s_started, s_hold;
static volatile bool s_ready;  // the station has started (Wi-Fi event)
static uint16_t s_me;
static void *s_notify;  // the game loop's task: woken when a result comes in or the station starts (ftm_wake_in)

// The window this node is in (s_win 0: none). Times after zero are on this node's clock (esp_timer).
enum { SESS_NONE, SESS_WAIT, SESS_RUNNING };
static int64_t s_win, s_win_end, s_last_win;  // its zero and end (network ms); the last one started or sat out
static int64_t s_last_end, s_last_coded = -1;  // this node's last window's end, the last mesh scan's start (network ms)
static uint64_t s_slot;   // the window's number in its epoch (for the logs)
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

// This node's own latest session to each node it calls (as initiator): for the distance mode's displays (main.c).
static ftm_own_t s_own[MAX_NODES];
static uint32_t s_win_ended;  // local ms the last window ended (0: none yet)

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

// No light sleep from just before the Wi-Fi driver is set up until its first window is over (or it's switched off, or
// SETUP_MS). Set up and not yet started is where vTaskStepTick's assert (a light sleep that ran past its wake time)
// hit three buttons on 2026-12-27, each within a second or so of the set-up, 30 s after a start.
#define SETUP_MS 90000
static esp_pm_lock_handle_t s_setup_lock;
static bool s_setup;
static uint32_t s_setup_at;
void ftm_setup_done(void)
{
    if (!s_setup) return;
    s_setup = false;
    esp_pm_lock_release(s_setup_lock);
    ESP_LOGI(TAG, "wifi set-up over after %lu ms: light sleep as before", (unsigned long)(ms_now() - s_setup_at));
}

void ftm_init(void)
{
    if (s_inited) return;
    if (!s_setup_lock) esp_pm_lock_create(ESP_PM_NO_LIGHT_SLEEP, 0, "wifi", &s_setup_lock);
    if (!s_setup && s_setup_lock && esp_pm_lock_acquire(s_setup_lock) == ESP_OK) {
        s_setup = true;
        s_setup_at = ms_now();
    }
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
    ftm_setup_done();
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

// The network: every node with a status saying it ranges from no longer ago than EXPIRE_MS, as of the last
// multiple of SHRINK_MS on network time. So it grows as soon as such a status is heard, and shrinks only at those
// moments, the same on every node that has the same statuses. A node posts its status at least every 29.5 min
// (main.c), so one still here never expires; one gone stays counted 30-40 min (its slot is kept, unused).
#define EXPIRE_MS (30 * 60 * 1000)
#define SHRINK_MS (10 * 60 * 1000)

static bool in_net(const peer_t *p, int64_t net)
{
    int64_t b = net / SHRINK_MS * SHRINK_MS;
    return p->used && p->part_at && p->part_at >= b - EXPIRE_MS;
}

// A node's entry; when they're all taken, the one heard of longest ago that isn't in the network makes room.
static peer_t *peer_make(uint16_t id, int64_t net)
{
    peer_t *p = peer_get(id, true);
    if (p) return p;
    peer_t *old = NULL;
    for (int k = 0; k < MAX_NODES; k++) {
        peer_t *q = &s_peer[k];
        if (in_net(q, net)) continue;
        if (!old || q->st_at < old->st_at) old = q;
    }
    if (!old) return NULL;
    memset(old, 0, sizeof *old);
    old->used = true;
    old->id = id;
    return old;
}

static int64_t s_net_seen;  // the newest network time this module has been given (for peer_make while replaying)

void ftm_peer_place(uint16_t id, const uint8_t mac[6])
{
    peer_t *p = peer_make(id, s_net_seen);
    if (!p) return;
    memcpy(p->mac, mac, 6);
    p->has_mac = true;
}

void ftm_peer_status(uint16_t id, int64_t at, uint8_t ftm)
{
    peer_t *p = peer_make(id, at > s_net_seen ? at : s_net_seen);
    if (!p) return;
    if (at >= p->st_at) p->st_at = at, p->ftm = ftm;
    if ((ftm == FTM_ST_FIXED || ftm == FTM_ST_MOBILE) && at > p->part_at) p->part_at = at;
}

void ftm_peer_offset(uint16_t id, int16_t cm)
{
    peer_t *p = peer_make(id, s_net_seen);
    if (p) p->off_cm = cm;
}

void ftm_tx_power(uint8_t qdbm) { s_tx_qdbm = qdbm; }

void ftm_config(bool on)
{
    if (on != s_on) ESP_LOGI(TAG, "ranging %s", on ? "on" : "off");
    s_on = on;
}

bool ftm_enabled(void) { return s_on; }
int ftm_fail_run(void) { return s_fail_run; }

// ---- this node's own sessions ----------------------------------------------------------

static void own_put(uint16_t id, uint16_t cm, uint8_t valid)
{
    ftm_own_t *o = NULL, *old = &s_own[0];
    for (int k = 0; k < MAX_NODES && !o; k++) {
        if (s_own[k].id == id) o = &s_own[k];
        else if (!s_own[k].id || (old->id && (int32_t)(s_own[k].at - old->at) < 0)) old = &s_own[k];
    }
    if (!o) o = old;
    const peer_t *p = peer_get(id, false);
    o->id = id, o->cm = cm, o->valid = valid, o->at = ms_now() | 1;
    o->off_cm = p ? p->off_cm : 0;
}

int ftm_own(ftm_own_t *out, int max)
{
    int n = 0;
    for (int k = 0; k < MAX_NODES && n < max; k++)
        if (s_own[k].id) out[n++] = s_own[k];
    return n;
}

uint32_t ftm_window_ended(void) { return s_win_ended; }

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

// ---- the radio schedule (design/map.md, "Radio schedule") ------------------------------------------------------
// One for the whole network, from its settings (config_t: the newest any node has, ftm_sched_put) and the node list,
// with no messages: every node works it out the same. On network time, in epochs of EPOCH_MS (the low 24 bits): from
// each epoch's start, cycles back to back, each a Coded scan for other nodes (the mesh scan), then k slots of the
// tracker scan (periods of the network's period) and an FTM window. The mesh scan's phase: inserted (its own time), in
// place of the cycle's last window, or during the first tracker scan (no time of its own). A window is FIRST_MS, its
// rounds (circle method: n - 1 per way, n odd as n + 1; one or both ways) and TAIL_MS. The last cycle of an epoch is
// cut short. A change (settings, the list) applies at once: what's due next is done; a window already running is
// finished, and a window less than GAP_MS after this node's last window's end is sat out (ranging's stability: late
// frames into a freed session, design/map.md).
#define CODED_SLOT_MS 600     // ble.c SCAN_MS: more than one 500-550 ms advert interval
#define BOTH_MAX_MS 1600      // auto: both ways in a window this long or shorter, otherwise one way
#define AUTO_CYCLE_MS 15000   // auto: as many slots as keep a cycle within this (at least 1)
#define GAP_MS 1000           // the least from this node's window's end to its next window's start
#define EPOCH_MS (1LL << 24)  // 4.66 h
enum { PH_INSERT = 0, PH_FTM = 1, PH_TRACKER = 2 };

typedef struct {
    int64_t ms;
    uint16_t by;
    uint8_t dir, phase, periods, coded;
    uint16_t period;
} sched_set_t;
static sched_set_t s_set = {.periods = 1, .period = 1000};  // (config_defaults)

void ftm_sched_put(int64_t ms, uint16_t by, uint8_t dir, uint8_t phase, uint16_t period, uint8_t periods, uint8_t coded)
{
    if (ms < s_set.ms || (ms == s_set.ms && by < s_set.by)) return;  // (an older one)
    s_set = (sched_set_t){.ms = ms, .by = by, .dir = dir > 2 ? 0 : dir, .phase = phase > 2 ? 0 : phase,
                          .periods = periods < 1 ? 1 : periods > 60 ? 60 : periods, .coded = coded,
                          .period = period < 100 ? 1000 : period > 60000 ? 60000 : period};
}

typedef struct {
    bool ok;            // a schedule: this node in it, with at least one other
    int n;
    uint16_t ids[MAX_NODES];
    uint16_t list_hash; // of ids (the scan log's SYNC)
    int rounds, passes; // rounds per pass, and 1 (one way) or 2 (both ways)
    int k;              // slots per cycle
    uint8_t phase;
    int64_t per;        // the period (tracker scan, reports and the scan log)
    int64_t w, l, c, m0, p;  // a window, the tracker scan, the mesh scan, a slot's offset in the cycle, a cycle
} sched_t;
static sched_t s_sc;

// The node list (this node too, by its own statuses), in id order.
static int node_list(uint16_t *ids, int64_t net)
{
    int n = 0;
    for (int k = 0; k < MAX_NODES; k++)
        if (in_net(&s_peer[k], net) && n < MAX_NODES) ids[n++] = s_peer[k].id;
    for (int a = 1; a < n; a++)
        for (int b = a; b > 0 && ids[b - 1] > ids[b]; b--) {
            uint16_t t = ids[b];
            ids[b] = ids[b - 1];
            ids[b - 1] = t;
        }
    return n;
}

// Mobile, by its latest status.
static bool is_mobile(uint16_t id)
{
    const peer_t *p = peer_get(id, false);
    return p && p->ftm == FTM_ST_MOBILE;
}

// Called in its rounds: its latest status says it ranges, and its MAC is known. (Otherwise its slot is kept, while
// it's in the list, but not called: nobody's listening.)
static bool callable(uint16_t id)
{
    const peer_t *p = peer_get(id, false);
    return p && p->has_mac && (p->ftm == FTM_ST_FIXED || p->ftm == FTM_ST_MOBILE);
}

static void sched_make(int64_t net, bool self_on, sched_t *s)
{
    s->n = node_list(s->ids, net);
    bool in = false;
    uint16_t h = (uint16_t)s->n;
    for (int k = 0; k < s->n; k++) {
        in |= s->ids[k] == s_me;
        h = (uint16_t)(h * 31 + s->ids[k]);
    }
    s->list_hash = h;
    s->ok = in && self_on && s->n >= 2 && s_me;
    const sched_set_t *q = &s_set;
    int m = s->n + (s->n & 1);
    s->rounds = s->n >= 2 ? m - 1 : 0;
    int64_t both = FIRST_MS + 2 * s->rounds * ROUND_MS + TAIL_MS;
    s->passes = q->dir == 1 ? 1 : q->dir == 2 ? 2 : both <= BOTH_MAX_MS ? 2 : 1;
    s->w = FIRST_MS + (int64_t)s->passes * s->rounds * ROUND_MS + TAIL_MS;
    s->per = q->period;
    s->l = (int64_t)q->periods * q->period;
    s->c = CODED_SLOT_MS;
    s->phase = q->phase;
    s->m0 = s->phase == PH_TRACKER ? 0 : s->c;
    // A cycle: m0 + k (l + w), less a window in the FTM phase (the mesh scan in its place).
    int64_t less = s->phase == PH_FTM ? s->w : 0;
    if (q->coded) s->k = q->coded;
    else s->k = (int)((AUTO_CYCLE_MS - s->m0 + less) / (s->l + s->w));
    if (s->k < 1) s->k = 1;
    if (s->phase == PH_FTM && s->k < 2) s->k = 2;  // (one slot whose window is the mesh scan: no ranging at all)
    s->p = s->m0 + s->k * (s->l + s->w) - less;
}

static bool has_window(const sched_t *s, int j) { return !(s->phase == PH_FTM && j == s->k - 1); }

// Where net is: its epoch's start and its cycle's start.
static void sched_pos(const sched_t *s, int64_t net, int64_t *ep, int64_t *cs)
{
    *ep = net / EPOCH_MS * EPOCH_MS;
    *cs = *ep + (net - *ep) / s->p * s->p;
}

// The scan log's and the reports' span (tracker periods, and the mesh scan when it has its own time; windows are
// gaps): the one net is in, or the next if net is in a gap. Returns its end; *start, its start.
static int64_t span_of(const sched_t *s, int64_t net, int64_t *start)
{
    int64_t ep = net / EPOCH_MS * EPOCH_MS, ep_end = ep + EPOCH_MS;
    if (!s->ok) {
        int64_t per = s_set.period;
        int64_t a = ep + (net - ep) / per * per, e = a + per;
        *start = a;
        return e > ep_end ? ep_end : e;
    }
    int64_t cs;
    sched_pos(s, net, &ep, &cs);
    int64_t off = net - cs, a, e;
    if (s->phase != PH_TRACKER && off < s->c) {
        a = cs, e = cs + s->c;
    } else {
        int64_t rel = off - s->m0, slot = s->l + s->w;
        int64_t j = rel / slot;
        if (j > s->k - 1) j = s->k - 1;
        int64_t so = rel - j * slot, ts = cs + s->m0 + j * slot;
        if (so < s->l) {
            a = ts + so / s->per * s->per, e = a + s->per;
        } else {  // (a window: the next span)
            int64_t nx = ts + s->l + s->w;
            if (j + 1 >= s->k || nx >= cs + s->p) {
                nx = cs + s->p;
                a = nx, e = nx + (s->phase != PH_TRACKER ? s->c : s->per);
            } else {
                a = nx, e = nx + s->per;
            }
        }
    }
    if (a >= ep_end) return span_of(s, ep_end, start);
    *start = a;
    return e > ep_end ? ep_end : e;
}

int64_t ftm_span(int64_t net, int64_t *start)
{
    int64_t a;
    int64_t e = span_of(&s_sc, net < 0 ? 0 : net, &a);
    if (start) *start = a;
    return e;
}

uint16_t ftm_sched_sum(void)
{
    const sched_t *s = &s_sc;
    if (!s->ok) return (uint16_t)(s_set.period ^ 0x5A5A);  // (no schedule: spans of the period alone)
    return (uint16_t)(s->list_hash ^ s->ok << 15 ^ s->phase << 13 ^ s->passes << 11 ^ s->k << 5 ^ s->per ^ s->l << 3);
}

int ftm_sync(uint8_t *b)
{
    const sched_t *s = &s_sc;
    if (!s->ok) {  // (spans of the period from each epoch's start: span_of)
        memset(b, 0, 8);
        wr16(b + 1, s_set.period);
        b[3] = 1;
        return 8;
    }
    b[0] = (uint8_t)(s->phase | (s->passes == 2 ? 4 : 0) | 8);
    wr16(b + 1, (uint16_t)s->per);
    b[3] = (uint8_t)(s->l / s->per);
    b[4] = (uint8_t)s->k;
    b[5] = (uint8_t)s->n;
    wr16(b + 6, s->list_hash);
    return 8;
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
static uint8_t slog_code(void) { return (uint8_t)(0x1F | (s_oi & 7) << 5); }

// num: the window's number in the schedule (cycle x k + slot). One way, windows 2i and 2i + 1 share the order, and
// take the two ways in turn, so every pair is ranged each way in two windows.
// num: the window's number in its epoch (cycle x k + slot). One way, windows 2i and 2i + 1 share the order and take
// the two ways in turn, so every pair is ranged each way in two windows.
static void win_start(int64_t zero, int64_t net, uint64_t num)
{
    const int n = s_sc.n;
    const uint16_t *ids = s_sc.ids;
    s_win = s_last_win = zero;
    s_win_end = zero + s_sc.w;
    s_slot = num;  // (the logs' name for it)
    s_w0 = ms_now() - (uint32_t)(net - zero);  // (zero, on the local clock)
    hold_scan(true);
    uint64_t slot = (s_sc.passes == 1 ? num / 2 : num) ^ (uint64_t)(zero / EPOCH_MS) << 32;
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
    // The circle method: place m-1 (n odd: a dummy, whose partner sits the round out) fixed, the rest turning; every
    // pair once in m-1 rounds, then again with the roles swapped.
    int m = n + (n & 1);
    s_order_n = 0;
    int last = s_sc.passes * (m - 1) - 1;  // (the window's last round)
    for (int st = 0; st < 2 * (m - 1); st++) {
        int pass = st / (m - 1), r = st % (m - 1);
        if (s_sc.passes == 1 && pass != (int)(num & 1)) continue;
        int rd = s_sc.passes == 1 ? r : st;  // (its round in this window)
        for (int i = 0; i < m / 2; i++) {
            int a = i == 0 ? m - 1 : (r + i) % (m - 1);
            int b = i == 0 ? r : (r - i + (m - 1)) % (m - 1);
            int ini = pass == 0 ? a : b, res = pass == 0 ? b : a;
            if (ini != me || res >= n || s_order_n >= MAX_NODES || !callable(pl[res])) continue;
            s_order[s_order_n] = pl[res];
            s_order_ch[s_order_n] = HOME_CH[res % 3];
            s_order_at[s_order_n] = (int16_t)(FIRST_MS + rd * ROUND_MS + CALL_MS);
            s_order_by[s_order_n] = (int16_t)(rd == last ? s_sc.w : FIRST_MS + (rd + 1) * ROUND_MS + CALL_MS);
            s_order_own[s_order_n++] = is_mobile(pl[res]) == mob;
        }
    }
    char places[MAX_NODES * 5 + 1] = "", calls[MAX_NODES * 22 + 1] = "";
    for (int k = 0; k < n; k++) snprintf(places + 5 * k, 6, " %04X", pl[k]);
    int o = 0;
    for (int k = 0; k < s_order_n && o < (int)sizeof calls - 22; k++)
        o += snprintf(calls + o, sizeof calls - o, " %04X@%d/ch%u%s", s_order[k], s_order_at[k], s_order_ch[k],
                      s_order_own[k] ? "/own" : "");
    ESP_LOGI(TAG, "slot %llu at net %lld: places%s; home %u; calls:%s", (unsigned long long)slot, (long long)zero, places,
             s_home, o ? calls : " none");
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
                         .ch = s_order_ch[s_oi]};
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
    s_win_ended = ms_now() | 1;
    ftm_setup_done();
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
    if (s_order_ch[s_oi] == s_home) {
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
    s_fail_run++;  // (back to 0 at a range)
    own_put(s_resp, 0xFFFF, 0);  // (a failure until its report says otherwise: ended, cut off or not started too)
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
static wifi_ftm_report_entry_t s_ent[32];  // (the game loop only) the last report's readings
static uint8_t s_ent_n;
static void get_report_now(res_t *r)
{
    wifi_ftm_report_entry_t *ent = s_ent;
    uint8_t n = r->frames;
    s_ent_n = 0;
    if (!n) {
        esp_wifi_ftm_get_report(NULL, 0);  // (frees it)
        return;
    }
    if (esp_wifi_ftm_get_report(ent, n) != ESP_OK) return;
    s_ent_n = n;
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
                             .ch = ours ? s_order_ch[s_oi] : 0};
            slog_ftm(&lr);
            uint8_t fr[2 + 5 * 32];  // each frame's reading, as it came (slog.h, SLOG_FRAMES)
            int m = 0;
            fr[m++] = (uint8_t)peer;
            fr[m++] = (uint8_t)(peer >> 8);
            for (int k = 0; k < s_ent_n; k++) {
                uint32_t ps = s_ent[k].rtt > 0xFFFFFE ? 0xFFFFFF : s_ent[k].rtt;
                fr[m++] = s_ent[k].dlog_token;
                fr[m++] = (uint8_t)s_ent[k].rssi;
                fr[m++] = (uint8_t)ps;
                fr[m++] = (uint8_t)(ps >> 8);
                fr[m++] = (uint8_t)(ps >> 16);
            }
            if (s_ent_n) slog_frames(fr, m);
            uint16_t cm = r.status == FTM_STATUS_SUCCESS ? (uint16_t)(r.cm > 0xFFFE ? 0xFFFE : r.cm) : 0xFFFF;
            if (ours && cm != 0xFFFF) s_fail_run = 0;
            if (cm == 0xFFFF) ESP_LOGI(TAG, "range to %04X: failed (%d)", peer, r.status);
            else ESP_LOGI(TAG, "range to %04X: %u cm (spread %u cm), %u of %u readings valid, RSSI %d dBm", peer, cm,
                          r.spread * 5u, r.valid, r.frames, r.rssi);
            range_put(s_me, peer, cm, r.spread);
            own_put(peer, cm, cm == 0xFFFF ? 0 : r.valid);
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

// The window due at net (its zero, its number; -1: none), the cycle's mesh scan's start (*mesh).
static int64_t due_window(int64_t net, uint64_t *num, int64_t *mesh)
{
    const sched_t *s = &s_sc;
    int64_t ep, cs;
    sched_pos(s, net, &ep, &cs);
    *mesh = cs;
    int64_t slot = s->l + s->w;
    for (int j = 0; j < s->k; j++) {
        if (!has_window(s, j)) continue;
        int64_t z = cs + s->m0 + j * slot + s->l;
        if (z > net) break;
        if (z + s->w > net && z + s->w <= ep + EPOCH_MS) {
            *num = (uint64_t)((cs - ep) / s->p) * (uint64_t)s->k + (uint64_t)j;
            return z;
        }
    }
    return -1;
}

// The next window's zero or mesh scan's start not yet taken (net itself if one is due now).
static int64_t next_start(int64_t net)
{
    const sched_t *s = &s_sc;
    int64_t ep, cs;
    sched_pos(s, net, &ep, &cs);
    if (cs != s_last_coded && net - cs < s->c / 2) return net;
    int64_t slot = s->l + s->w;
    for (int j = 0; j < s->k; j++) {
        if (!has_window(s, j)) continue;
        int64_t z = cs + s->m0 + j * slot + s->l;
        if (z + s->w > ep + EPOCH_MS) break;
        if (z != s_last_win && net - z < START_LATE_MS) return z > net ? z : net;
    }
    int64_t nx = cs + s->p;
    return nx > ep + EPOCH_MS ? ep + EPOCH_MS : nx;
}

int32_t ftm_wake_in(int64_t net_ms)
{
    if (!s_inited || !s_on || !s_sc.ok) return -1;
    s_asked_at = net_ms;
    int64_t t;
    if (!s_win) {
        // The next zero, or now if this one hasn't been taken yet: the clock can pass zero between the pass that
        // looked and this question (the loop then slept a whole slot, until a BLE frame woke it, and sat out).
        t = next_start(net_ms);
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
    if (s_setup && ms_now() - s_setup_at >= SETUP_MS) ftm_setup_done();
    if (net_ms > s_net_seen) s_net_seen = net_ms;
    bool on = s_inited && s_on && allowed && me && net_ms >= 0;
    if (net_ms >= 0) sched_make(net_ms, on, &s_sc);
    else s_sc.ok = false;
    uint16_t sum = ftm_sched_sum();
    if (sum != s_list_sum) {
        s_list_sum = sum;
        char who[MAX_NODES * 5 + 1] = "";
        for (int k = 0; k < s_sc.n && k < MAX_NODES; k++) snprintf(who + 5 * k, 6, " %04X", s_sc.ids[k]);
        ESP_LOGI(TAG, "schedule at net %lld: nodes %d (%s)%s; windows of %lld ms (%s), tracker scan %lld ms (periods of "
                 "%lld), %d per cycle, mesh scan %s, cycles of %lld ms", (long long)net_ms, s_sc.n,
                 s_sc.n ? who + 1 : "none", s_sc.ok ? "" : ", not ranging here", (long long)s_sc.w,
                 s_sc.passes == 2 ? "both ways" : "one way", (long long)s_sc.l, (long long)s_sc.per, s_sc.k,
                 (const char *[]){"inserted", "in place of a window", "during the tracker scan"}[s_sc.phase],
                 (long long)s_sc.p);
    }
    ble_coded_by_schedule(s_sc.ok);
    if (!on) {
        if (s_win) {
            win_end();
            if (net_ms >= 0) s_last_end = net_ms;
        }
        if (s_started) {
            ESP_LOGI(TAG, "ranging stopped");
            wifi_stop();
        }
        hold_scan(false);
        return;
    }
    drain(net_ms, emit);
    if (s_win && net_ms >= s_win_end) {
        win_end();
        s_last_end = net_ms;
    }
    if (!s_win && s_sc.ok) {
        uint64_t num = 0;
        int64_t mesh;
        int64_t z = due_window(net_ms, &num, &mesh);
        if (mesh != s_last_coded && net_ms - mesh < s_sc.c / 2) {
            s_last_coded = mesh;
            ble_coded_scan_now();
        }
        if (z >= 0 && z != s_last_win) {
            int64_t off = net_ms - z;
            if (off > START_LATE_MS) {
                s_last_win = z;
                ESP_LOGW(TAG, "window %llu at net %lld: sat out, %lld ms late (last pass at %lld ms, the loop last asked at "
                         "%lld ms and was told %lld ms; all from zero)", (unsigned long long)num, (long long)z, (long long)off,
                         (long long)(s_ticked_at - z), (long long)(s_asked_at - z), (long long)(s_asked_for - z));
            } else if (s_last_end && z - s_last_end < GAP_MS) {
                s_last_win = z;
                ESP_LOGI(TAG, "window %llu at net %lld: sat out, %lld ms after this node's last one ended",
                         (unsigned long long)num, (long long)z, (long long)(z - s_last_end));
            } else {
                win_start(z, net_ms, num);
            }
        }
    }
    if (s_win) deadline_tick(net_ms);
    if (s_win && s_sess == SESS_WAIT && net_ms >= s_win + s_call_ms && s_ready) call();
    s_ticked_at = net_ms;
}

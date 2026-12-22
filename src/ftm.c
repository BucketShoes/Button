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

// The schedule (design/map.md, "Radio schedule"; sched_make below): cycles back to back on network time from 0, each
// slots of a Wi-Fi window then the BLE device scan with Wi-Fi stopped, then a Coded scan slot. The BLE device scan is
// held for the whole window on every node in it, and the scan log's spans follow the schedule (ftm_span_end), so
// each is all scanning or all not. "Zero" below is a window's start on network time.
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

#define NB_MAX 10
// What decides the schedule (the node list, below) is taken as it was DELAY_MS ago by the events' own times, so every
// node changes together however late an event reached it: each peer keeps a short history of what its events said.
#define DELAY_MS 15000
#define HIST 4
typedef struct {
    int64_t at;  // the event's network time
    uint8_t v;   // place: HV_PLACE | HV_FTM | HV_MOBILE; power: 1 off
} hval_t;
enum { HV_PLACE = 1, HV_FTM = 2, HV_MOBILE = 4 };
typedef struct {
    int64_t at;
    uint8_t nn;
    uint16_t nb[NB_MAX];  // its working links
} hlinks_t;
typedef struct {
    bool used;
    uint16_t id;
    uint8_t mac[6];       // its SoftAP MAC, from its latest place event
    int16_t off_cm;       // its FTM offset, from its latest settings (config_t.ftm_offset_cm)
    hval_t hpl[HIST], hpw[HIST];
    hlinks_t hlk[HIST];
    uint8_t npl, npw, nlk;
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
static uint16_t s_win_sum;  // the schedule (s_list_sum) the last window started on
static int64_t s_last_end, s_last_coded;  // the last window's end, the last Coded slot's start (network ms)
static uint64_t s_slot;   // the scan log's record of the window: its zero, 100 ms (slog_ftm_t.slot)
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

// Network ms less DELAY_MS at the last ftm_tick: history entries at or before it are in effect. INT64_MIN: not
// known yet (the timeline's replay at start-up, oldest first): a full history then gives up its oldest.
static int64_t s_cut = INT64_MIN;

// Where an entry at `at` goes in a history of *n (oldest first), room made if it's full; -1: not kept (the same as
// the one before it, or older than everything kept while what's kept is already in effect).
static int hist_slot(const int64_t *at0, size_t stride, uint8_t *n, int64_t at, bool *replace)
{
#define AT(i) (*(const int64_t *)((const uint8_t *)at0 + (size_t)(i) * stride))
    int i = *n;
    while (i > 0 && AT(i - 1) > at) i--;
    *replace = i > 0 && AT(i - 1) == at;
    if (*replace) return i - 1;
    if (*n < HIST) return i;
    if (s_cut == INT64_MIN || AT(1) <= s_cut) {  // (the oldest is no longer needed)
        memmove((uint8_t *)at0, (const uint8_t *)at0 + stride, (HIST - 1) * stride);
        (*n)--;
        return i - 1;  // (-1: older than everything kept, and that's already in effect)
    }
    (*n)--;  // (the newest one not in effect yet gives way)
    return i > *n ? *n : i;
#undef AT
}
static void hval_put(hval_t *h, uint8_t *n, int64_t at, uint8_t v)
{
    bool rep;
    int i = hist_slot(&h[0].at, sizeof h[0], n, at, &rep);
    if (i < 0) return;
    if (rep) { h[i].v = v; return; }
    if (i == *n && i > 0 && h[i - 1].v == v) return;  // (newest, and no change)
    memmove(h + i + 1, h + i, (*n - i) * sizeof h[0]);
    h[i] = (hval_t){.at = at, .v = v};
    (*n)++;
}
static uint8_t hval_at(const hval_t *h, uint8_t n, int64_t cut, uint8_t def)
{
    for (int i = n - 1; i >= 0; i--)
        if (h[i].at <= cut) return h[i].v;
    return def;
}
static const hlinks_t *hlinks_at(const peer_t *p, int64_t cut)
{
    for (int i = p->nlk - 1; i >= 0; i--)
        if (p->hlk[i].at <= cut) return &p->hlk[i];
    return NULL;
}

void ftm_peer_place(uint16_t id, int64_t at, uint8_t mode, uint8_t flags, const uint8_t mac[6])
{
    peer_t *p = peer_get(id, true);
    if (!p) return;
    memcpy(p->mac, mac, 6);
    hval_put(p->hpl, &p->npl, at, HV_PLACE | (flags & PLACE_FTM ? HV_FTM : 0) | (mode == PLACE_MOBILE ? HV_MOBILE : 0));
}

void ftm_peer_power(uint16_t id, int64_t at, bool on)
{
    peer_t *p = peer_get(id, true);
    if (p) hval_put(p->hpw, &p->npw, at, on ? 0 : 1);
}

void ftm_self_mode(uint8_t mode) { s_self_mode = mode; }

void ftm_peer_offset(uint16_t id, int16_t cm)
{
    peer_t *p = peer_get(id, true);
    if (p) p->off_cm = cm;
}

void ftm_peer_links(uint16_t id, int64_t at, const uint16_t *ids, int n)
{
    peer_t *p = peer_get(id, true);
    if (!p) return;
    hlinks_t l = {.at = at, .nn = (uint8_t)(n > NB_MAX ? NB_MAX : n)};
    memcpy(l.nb, ids, l.nn * sizeof ids[0]);
    bool rep;
    int i = hist_slot(&p->hlk[0].at, sizeof p->hlk[0], &p->nlk, at, &rep);
    if (i < 0) return;
    if (rep) { p->hlk[i] = l; return; }
    if (i == p->nlk && i > 0 && p->hlk[i - 1].nn == l.nn && !memcmp(p->hlk[i - 1].nb, l.nb, l.nn * sizeof l.nb[0])) return;
    memmove(p->hlk + i + 1, p->hlk + i, (p->nlk - i) * sizeof p->hlk[0]);
    p->hlk[i] = l;
    p->nlk++;
}

// In the network as of cut, as every node can tell from the same events: another node that wasn't off listed it
// among its links. (A node from an old log that nobody links to any more is left out.)
static bool linked_by_other(uint16_t id, int64_t cut)
{
    for (int k = 0; k < MAX_NODES; k++) {
        const peer_t *y = &s_peer[k];
        if (!y->used || y->id == id || hval_at(y->hpw, y->npw, cut, 0)) continue;
        const hlinks_t *l = hlinks_at(y, cut);
        for (int j = 0; l && j < l->nn; j++)
            if (l->nb[j] == id) return true;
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

// ---- the schedule ------------------------------------------------------------------------

// Every node whose place event says it can range, not known to be off, and that another node lists among its links
// (and this node, if ranging is on here), in id order.
// Known limit: every node must work this out alike, but it comes from each node's own copy of the events. A node
// missing a PLACE, POWER or STATUS event (an event-list hole: design/notes/event-gap-2026-12-14.md) can count a
// different n, so a different slot length, and its windows don't line up with the others' until a snapshot puts
// it right (up to 30 min). To fix with the hole check (design/plans.md, "network formats review").
// From 2026-12-23 as of cut (DELAY_MS ago), this node included only by its own events, as the others see it.
static int node_list(uint16_t *ids, int64_t cut)
{
    int n = 0;
    for (int k = 0; k < MAX_NODES; k++) {
        const peer_t *p = &s_peer[k];
        if (!p->used) continue;
        uint8_t pl = hval_at(p->hpl, p->npl, cut, 0);
        if (!(pl & HV_PLACE) || !(pl & HV_FTM) || hval_at(p->hpw, p->npw, cut, 0)) continue;
        if (!linked_by_other(p->id, cut)) continue;
        if (n < MAX_NODES) ids[n++] = p->id;
    }
    for (int a = 1; a < n; a++)
        for (int b = a; b > 0 && ids[b - 1] > ids[b]; b--) {
            uint16_t t = ids[b];
            ids[b] = ids[b - 1];
            ids[b - 1] = t;
        }
    return n;
}

// Mobile, or fixed (free or locked): its place event's mode, as of the schedule's cut.
static bool is_mobile(uint16_t id)
{
    const peer_t *p = peer_get(id, false);
    return p && (hval_at(p->hpl, p->npl, s_cut, 0) & HV_MOBILE);
}

// ---- the radio schedule (design/map.md, "Radio schedule") ------------------------------------------------------
// One for the whole network, from its settings (config_t.ftm_dir, scan_spans, coded_every: the newest set any node
// has, in effect DELAY_MS after it was made) and the node list. A cycle is k slots, each a window then the BLE device
// scan (scan_spans x span_ms), then a Coded scan slot; cycles back to back from network time 0. A window is
// FIRST_MS, its rounds (circle method: n - 1, n odd as n + 1; one or both ways) and TAIL_MS. A change (settings or the
// node list) moves everything at once, DELAY_MS after the event: a window under way is finished, and a window less
// than GAP_MS after the last one's end is sat out (no session started that would have to be cut off).
#define CODED_SLOT_MS 600     // ble.c SCAN_MS: more than one 500-550 ms advert interval
#define BOTH_MAX_MS 1600      // auto: both ways in a window this long or shorter, otherwise one way
#define AUTO_CYCLE_MS 15000   // auto: as many slots before the Coded scan as fit in this (at least 1)
#define GAP_MS 1000           // the least from one window's end to the next one's start
typedef struct {
    uint32_t ds;
    uint16_t by, span;
    uint8_t dir, spans, coded;
} sched_set_t;
#define SETS 4
static sched_set_t s_sets[SETS];  // the newest settings heard, oldest first by (ds, by)
static int s_nsets;
static bool set_newer(const sched_set_t *a, const sched_set_t *b) { return a->ds > b->ds || (a->ds == b->ds && a->by > b->by); }

void ftm_sched_put(uint32_t ds, uint16_t by, uint8_t dir, uint8_t spans, uint8_t coded, uint16_t span_ms)
{
    sched_set_t q = {.ds = ds, .by = by, .dir = dir > 2 ? 0 : dir, .spans = spans < 1 ? 1 : spans > 60 ? 60 : spans,
                     .coded = coded, .span = span_ms < 100 ? 1000 : span_ms > 60000 ? 60000 : span_ms};
    int i = s_nsets;
    while (i > 0 && set_newer(&s_sets[i - 1], &q)) i--;
    if (i > 0 && s_sets[i - 1].ds == ds && s_sets[i - 1].by == by) return;  // (heard already)
    if (s_nsets == SETS) {
        if (s_cut == INT64_MIN || (int64_t)s_sets[1].ds * 100 <= s_cut) {
            memmove(s_sets, s_sets + 1, (SETS - 1) * sizeof s_sets[0]);
            s_nsets--;
            if (--i < 0) return;
        } else {
            s_nsets--;
            if (i > s_nsets) i = s_nsets;
        }
    }
    memmove(s_sets + i + 1, s_sets + i, (s_nsets - i) * sizeof s_sets[0]);
    s_sets[i] = q;
    s_nsets++;
}
static sched_set_t set_at(int64_t cut)
{
    for (int i = s_nsets - 1; i >= 0; i--)
        if ((int64_t)s_sets[i].ds * 100 <= cut) return s_sets[i];
    return (sched_set_t){.dir = 0, .spans = 1, .coded = 0, .span = 1000};  // (config_defaults)
}

typedef struct {
    bool ok;            // a schedule: this node in it, with at least one other
    int n;
    uint16_t ids[MAX_NODES];
    int rounds, passes; // rounds per pass, and 1 (one way) or 2 (both ways)
    int k;              // slots per cycle
    int64_t span;       // a span of the BLE scan
    int64_t w, l, c, p; // a window, the BLE scan after it, the Coded slot, a cycle
} sched_t;
static sched_t s_sc;

static void sched_make(int64_t net, sched_t *s)
{
    int64_t cut = net - DELAY_MS;
    s->n = node_list(s->ids, cut);
    s->ok = false;
    for (int k = 0; k < s->n; k++) s->ok |= s->ids[k] == s_me;
    s->ok = s->ok && s->n >= 2 && s_me;
    sched_set_t q = set_at(cut);
    int m = s->n + (s->n & 1);
    s->rounds = s->n >= 2 ? m - 1 : 0;
    int64_t both = FIRST_MS + 2 * s->rounds * ROUND_MS + TAIL_MS;
    s->passes = q.dir == 1 ? 1 : q.dir == 2 ? 2 : both <= BOTH_MAX_MS ? 2 : 1;
    s->w = FIRST_MS + (int64_t)s->passes * s->rounds * ROUND_MS + TAIL_MS;
    s->span = q.span;
    s->l = (int64_t)q.spans * q.span;
    s->c = CODED_SLOT_MS;
    s->k = q.coded ? q.coded : (int)((AUTO_CYCLE_MS - s->c) / (s->w + s->l));  // (the cycle, Coded slot too, in 15 s)
    if (s->k < 1) s->k = 1;
    s->p = s->k * (s->w + s->l) + s->c;
}

// Where net is in the schedule: its cycle's start, the slot (k: the Coded slot) and how far into it.
static void sched_pos(const sched_t *s, int64_t net, int64_t *cyc, int *j, int64_t *off)
{
    int64_t c = net / s->p;
    *cyc = c * s->p;
    int64_t in = net - *cyc;
    *j = (int)(in / (s->w + s->l));
    if (*j > s->k) *j = s->k;
    *off = in - (int64_t)*j * (s->w + s->l);
}

int64_t ftm_span_end(int64_t net)
{
    if (!s_sc.ok || net < 0) {
        int64_t sp = set_at(net - DELAY_MS).span;  // (the setting's, also with no schedule)
        return (net / sp + 1) * sp;
    }
    int64_t cyc, off;
    int j;
    sched_pos(&s_sc, net, &cyc, &j, &off);
    int64_t z = cyc + (int64_t)j * (s_sc.w + s_sc.l);
    if (j == s_sc.k) return z + s_sc.c;    // (the Coded slot: one span)
    if (off < s_sc.w) return z + s_sc.w;   // (the window)
    int64_t e = z + s_sc.w + ((off - s_sc.w) / s_sc.span + 1) * s_sc.span;
    return e > z + s_sc.w + s_sc.l ? z + s_sc.w + s_sc.l : e;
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
static void win_start(int64_t zero, int64_t net, uint64_t num)
{
    const int n = s_sc.n;
    const uint16_t *ids = s_sc.ids;
    s_win = s_last_win = zero;
    s_win_end = zero + s_sc.w;
    s_slot = (uint64_t)(zero / 100);  // (the scan log's record: the window's zero, 100 ms, from 2026-12-23: slog.h)
    s_w0 = ms_now() - (uint32_t)(net - zero);  // (zero, on the local clock)
    hold_scan(true);
    uint64_t slot = s_sc.passes == 1 ? num / 2 : num;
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
            if (ini != me || res >= n || s_order_n >= MAX_NODES) continue;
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
    s_win_ended = ms_now() | 1;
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

// The next window's zero or Coded slot's start not yet taken, from net (net itself if one is due now).
static int64_t next_start(int64_t net)
{
    int64_t cyc, off;
    int j;
    sched_pos(&s_sc, net, &cyc, &j, &off);
    for (int step = 0; step < 3; step++) {
        int64_t z = cyc + (int64_t)j * (s_sc.w + s_sc.l);
        bool due = j == s_sc.k ? z != s_last_coded && net - z < s_sc.c / 2 : z != s_last_win && net - z < START_LATE_MS;
        if (due) return z > net ? z : net;
        if (++j > s_sc.k) j = 0, cyc += s_sc.p;
    }
    return cyc;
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
    if (net_ms >= 0) s_cut = net_ms - DELAY_MS;
    if (!s_inited || !s_on || !allowed || !me || net_ms < 0) {
        if (s_win) {
            win_end();
            if (net_ms >= 0) s_last_end = net_ms;
        }
        if (s_started) {
            ESP_LOGI(TAG, "ranging stopped");
            wifi_stop();
        }
        hold_scan(false);
        s_sc.ok = false;
        ble_coded_by_schedule(false);
        return;
    }
    drain(net_ms, emit);
    if (s_win && net_ms >= s_win_end) {
        win_end();
        s_last_end = net_ms;
    }
    sched_make(net_ms, &s_sc);
    uint16_t sum = (uint16_t)(s_sc.n ^ s_sc.w << 3 ^ s_sc.l << 5 ^ s_sc.span << 7 ^ s_sc.k << 9 ^ s_sc.ok << 15);
    for (int k = 0; k < s_sc.n; k++) sum = (uint16_t)(sum * 31 + s_sc.ids[k]);
    if (sum != s_list_sum) {
        s_list_sum = sum;
        char who[MAX_NODES * 5 + 1] = "";
        for (int k = 0; k < s_sc.n && k < MAX_NODES; k++) snprintf(who + 5 * k, 6, " %04X", s_sc.ids[k]);
        ESP_LOGI(TAG, "schedule from net %lld: nodes %d (%s)%s; windows of %lld ms (%s), BLE scan %lld ms (spans of %lld), "
                 "a Coded scan after every %d, cycles of %lld ms", (long long)net_ms, s_sc.n, s_sc.n ? who + 1 : "none",
                 s_sc.ok ? "" : ", this node not in it", (long long)s_sc.w, s_sc.passes == 2 ? "both ways" : "one way",
                 (long long)s_sc.l, (long long)s_sc.span, s_sc.k, (long long)s_sc.p);
    }
    ble_coded_by_schedule(s_sc.ok);
    if (!s_win && s_sc.ok) {
        int64_t cyc, off;
        int j;
        sched_pos(&s_sc, net_ms, &cyc, &j, &off);
        int64_t z = cyc + (int64_t)j * (s_sc.w + s_sc.l);
        if (j == s_sc.k) {  // (the Coded slot)
            if (z != s_last_coded && off < s_sc.c / 2) {
                s_last_coded = z;
                ble_coded_scan_now();
            }
        } else if (z != s_last_win && off < s_sc.w) {
            uint64_t num = (uint64_t)(net_ms / s_sc.p) * (uint64_t)s_sc.k + (uint64_t)j;
            if (off > START_LATE_MS) {
                s_last_win = z;
                ESP_LOGW(TAG, "window %llu at net %lld: sat out, %lld ms late (last pass at %lld ms, the loop last asked at "
                         "%lld ms and was told %lld ms; all from zero)", (unsigned long long)num, (long long)z, (long long)off,
                         (long long)(s_ticked_at - z), (long long)(s_asked_at - z), (long long)(s_asked_for - z));
            } else if (s_last_end && sum != s_win_sum && z - s_last_end < GAP_MS) {  // (only at a change)
                s_last_win = z;
                ESP_LOGI(TAG, "window %llu at net %lld: sat out, %lld ms after the last one's end (the schedule changed)",
                         (unsigned long long)num, (long long)z, (long long)(z - s_last_end));
            } else {
                win_start(z, net_ms, num);
                s_win_sum = sum;
            }
        }
    }
    if (s_win) deadline_tick(net_ms);
    if (s_win && s_sess == SESS_WAIT && net_ms >= s_win + s_call_ms && s_ready) call();
    s_ticked_at = net_ms;
}

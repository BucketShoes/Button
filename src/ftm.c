#include "ftm.h"
#include <string.h>
#include "ble.h"
#include "slog.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "esp_random.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "ftm";

// The schedule (design/map.md, "Ranging"). Every node works it out the same way from the same list of nodes,
// so it needs no messages: the list is every node whose place event says it can range, not known to be off.
#define FTM_ROUND_MS 180000   // a full round (every pair) from each multiple of this network time, its turns spread
                              // evenly through it ("Range now": back to back)
#define FTM_MOBILE_MS 15000   // a mobile round half-way between multiples of this
#define SESSION_MS 2000       // one initiator's turn with one responder. IDF starts a session about 0.9 s after asking
                              // (non-ASAP), then two bursts 100 ms apart: asking to result took 1.07 s median, 1.37 s
                              // at the 95th percentile and 2.15 s at most (1829 sessions, 2026-12-11/12). Every node
                              // must agree.
#define AP_LEAD_MS 150        // a responder's AP is up this long before its slot (clocks agree only so well)
#define AP_LAG_MS 150         // and after
#define WIFI_LEAD_MS 300      // Wi-Fi is started this long before this node's first turn in a round
#define END_GRACE_MS 300      // a session still going this long after its turn is ended
#define LATE_MS 2000          // a round's start more than this long ago (network time jumped): skipped
#define MOBILE_HEARD_MS 30000 // a mobile round: only a mobile node whose BLE advert this one heard this recently
#define FRM_COUNT 16          // FTM frames asked for per session (IDF made it 2 bursts of 8 on hardware)
#define FTM_TX_QDBM 40        // +10 dBm
#define MAX_NODES 32
#define MAX_ACTS 64
#define TURN_GUARD_MS (AP_LEAD_MS + AP_LAG_MS + END_GRACE_MS)  // a full-round turn kept this far from a mobile round
#define RANGES 256
// Test rounds (ftm_test): every TEST_EVERY_MS of network time (or as soon after as the last one has ended), each
// node in turn is the responder for a slot, and every other node ranges it, all asking at once, a set time before or
// after the AP comes up, with the AP beaconing every 100 TU (IDF's least and default; 1000 and 300 were tried
// before): each round tries the next of the four ask times.
#define TEST_EVERY_MS 30000
#define TEST_TURN_MS 1400     // an initiator's turn after the AP comes up (or after it asks, if later): a beacon
                              // interval's wait at most, two bursts, slack
#define TEST_EACH_MS 400      // added to the turn for each initiator past the first (on hardware the responder spaced
                              // their first bursts about 340 ms apart, with 1000 TU beacons)
#define TEST_GAP_MS 300       // between one responder's AP going down and the next one's coming up
#define TEST_PLAN_AHEAD_MS 3000  // a test round is planned this long before it starts (its first asks can be 1 s early)
#define TEST_WIFI_LEAD_MS 1500  // Wi-Fi started this long before a test turn: a start sometimes takes 0.5 or 1 s to be
                                // ready (138 of 376 on 059A, 2026-12), which would make the ask late

#define NB_MAX 10
typedef struct {
    bool used, place, off;
    uint16_t id;
    uint8_t mode, flags, mac[6];
    uint8_t nn;
    uint16_t nb[NB_MAX];  // its working links, from its latest status
} peer_t;
static peer_t s_peer[MAX_NODES];

enum { ROLE_AP, ROLE_INIT };
enum { ST_WAIT, ST_RUNNING, ST_DONE };
typedef struct {
    int64_t start, end;
    uint32_t asked_ms;  // local ms the session was asked for
    uint16_t peer;
    uint8_t role, state;
    uint8_t test;  // slog_ftm_t.test
} act_t;  // (the turns of a full round and of mobile rounds, side by side)
static act_t s_act[MAX_ACTS];
static int s_nact;
static int64_t s_full_end, s_burst_end, s_mobile_end;  // the full round's last turn's end (every node works out the same); a "Range now"'s
static int64_t s_next_full, s_next_mobile, s_req_at;
static bool s_test, s_sta_kept;  // the test settings (ftm_test)
static int64_t s_next_test, s_test_end;
// When the initiators ask, after the AP comes up, plus up to ASK_JITTER_MS more at random (each initiator its own). Asking
// before it costs a retry about 500 ms later (2026-12-14, 100 TU: -600/-300/-100 ms gave first bursts at +450/+280/
// +450 ms median, +20 ms at +147 ms but 94 % against 97-99 %).
static const int16_t ASK_MS[4] = {20, 10, 50, 100};
static const int16_t ASK_JITTER_MS[4] = {0, 10, 20, 0};
static const uint16_t BEACON_TU[4] = {1000, 300, 100, 100};  // (slog_ftm_t.test bits 4-5)
#define TEST_BEACON 2  // the test rounds' beacon interval, BEACON_TU[TEST_BEACON]
static uint16_t s_beacon_tu = 1000;  // the AP's next beacon interval (a test round's slot sets it)
static void *s_notify;  // the game loop's task: woken when a result comes in (ftm_wake_in)
static volatile uint32_t s_ap_started_ms;  // IDF's AP_START event came (local ms; 0: not since the AP was asked for)
static uint32_t s_ap_asked_ms;

static bool s_inited, s_on;
static bool s_started, s_ap, s_hold;
static volatile bool s_ready;  // the station has started (Wi-Fi event)
static uint16_t s_me;
static uint8_t s_self_mode;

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

static void acts_clear(void);
static uint32_t ms_now(void) { return (uint32_t)(esp_timer_get_time() / 1000); }
static inline void wr16(uint8_t *p, uint16_t v) { p[0] = v; p[1] = v >> 8; }
static inline uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }

// ---- Wi-Fi ----------------------------------------------------------------------------

static void on_wifi(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (id == WIFI_EVENT_STA_START) {
        // The station sits on FTM_CHANNEL, so a session needs no channel change. (Keeping it on another channel
        // made no difference on hardware: IDF still negotiated a non-ASAP session starting about a second later.)
        esp_err_t err = esp_wifi_set_channel(FTM_HOME_CHANNEL, WIFI_SECOND_CHAN_NONE);
        if (err != ESP_OK) ESP_LOGW(TAG, "channel: %s", esp_err_to_name(err));
        s_ready = true;
        if (s_notify) xTaskNotifyGive((TaskHandle_t)s_notify);  // (a turn may be waiting to ask)
    } else if (id == WIFI_EVENT_AP_START) {
        s_ap_started_ms = ms_now();  // (logged by run(), against when it was asked for)
    } else if (id == WIFI_EVENT_STA_STOP) {
        s_ready = false;
    } else if (id == WIFI_EVENT_FTM_REPORT) {
        const wifi_event_ftm_report_t *e = data;
        res_t r = {.status = (uint8_t)e->status, .cm = e->dist_est, .spread = 255, .rtt_raw = e->rtt_raw, .rtt_est = e->rtt_est};
        memcpy(r.mac, e->peer_mac, 6);
        // The spread of the round trips (half the range of them, as a distance): how much to trust it.
        static wifi_ftm_report_entry_t ent[32];  // (the event task only)
        uint8_t n = e->ftm_report_num_entries > 32 ? 32 : e->ftm_report_num_entries;
        r.frames = n;
        if (n && esp_wifi_ftm_get_report(ent, n) == ESP_OK) {
            uint32_t lo = UINT32_MAX, hi = 0;
            int rs = 0;
            for (int k = 0; k < n; k++) {
                if (ent[k].rtt == UINT32_MAX) continue;
                r.valid++;
                rs += ent[k].rssi;
                if (ent[k].rtt < lo) lo = ent[k].rtt;
                if (ent[k].rtt > hi) hi = ent[k].rtt;
            }
            // rtt in ps; one way, half the range: (hi - lo) / 2 / 2 x 0.03 cm/ps, in 5 cm units.
            if (hi >= lo) {
                uint32_t cm = (hi - lo) * 3 / 400;
                r.spread = (uint8_t)(cm / 5 > 254 ? 254 : cm / 5);
            }
            if (r.valid) r.rssi = (int8_t)(rs / r.valid);
        } else if (!n) {
            esp_wifi_ftm_get_report(NULL, 0);  // (frees it)
        }
        taskENTER_CRITICAL(&s_mux);
        if ((uint8_t)(s_res_w - s_res_r) < 8) s_res[s_res_w++ % 8] = r;
        taskEXIT_CRITICAL(&s_mux);
        if (s_notify) xTaskNotifyGive((TaskHandle_t)s_notify);  // (the game loop takes it, and the scan goes back on)
    }
}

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
    esp_wifi_set_storage(WIFI_STORAGE_RAM);
    esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi, NULL);
    s_inited = true;
    ESP_LOGI(TAG, "wifi ready (stopped), FTM on channel %d", FTM_CHANNEL);
}

void ftm_stop(void)
{
    if (!s_inited) return;
    if (s_started) esp_wifi_stop();
    s_started = s_ap = false;
    esp_event_handler_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi);
    esp_wifi_deinit();
    s_inited = false;
}

void ftm_softap_mac(uint8_t mac[6])
{
    if (esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP) != ESP_OK) memset(mac, 0, 6);
}

static void wifi_up(void)
{
    if (s_started) return;
    esp_wifi_set_mode(WIFI_MODE_STA);
    esp_err_t err = esp_wifi_start();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "wifi start: %s", esp_err_to_name(err));
        return;
    }
    // Wi-Fi's default is about +20 dBm: +10 leaves 10 dB in hand for range, and overloads a close receiver less
    // (a pile when calibrating). In 0.25 dBm units; it applies to the station and the AP alike.
    err = esp_wifi_set_max_tx_power(FTM_TX_QDBM);
    if (err != ESP_OK) ESP_LOGW(TAG, "wifi power: %s", esp_err_to_name(err));
    s_started = true;
}

static void wifi_down(void)
{
    if (!s_started) return;
    esp_wifi_stop();
    s_started = s_ap = false;
    s_ready = false;
}

static void ap_set(bool on)
{
    if (on == s_ap || !s_started) return;
    if (on) {
        esp_wifi_set_mode(WIFI_MODE_APSTA);
        wifi_config_t c = {0};
        int n = snprintf((char *)c.ap.ssid, sizeof c.ap.ssid, "btn-%04X", s_me);
        c.ap.ssid_len = (uint8_t)n;
        c.ap.channel = FTM_CHANNEL;
        c.ap.authmode = WIFI_AUTH_OPEN;
        c.ap.ssid_hidden = 1;
        c.ap.max_connection = 1;
        c.ap.beacon_interval = s_beacon_tu;  // (1000 usually: an FTM session's first burst waits for a beacon time)
        c.ap.ftm_responder = true;
        esp_err_t err = esp_wifi_set_config(WIFI_IF_AP, &c);
        if (err != ESP_OK) ESP_LOGW(TAG, "ap config: %s", esp_err_to_name(err));
    } else {
        esp_wifi_set_mode(WIFI_MODE_STA);
        esp_wifi_set_channel(FTM_HOME_CHANNEL, WIFI_SECOND_CHAN_NONE);  // (the AP had it on FTM_CHANNEL)
    }
    s_ap = on;
}

static void hold_scan(bool on)
{
    if (on == s_hold) return;
    s_hold = on;
    ble_scan_hold(on);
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

void ftm_config(bool on)
{
    if (on != s_on) ESP_LOGI(TAG, "ranging %s", on ? "on" : "off");
    s_on = on;
}

bool ftm_enabled(void) { return s_on; }

void ftm_round_at(int64_t net_ms) { s_req_at = net_ms; }

void ftm_test(bool on, bool sta_kept)
{
    if (on != s_test || sta_kept != s_sta_kept)
        ESP_LOGI(TAG, "test rounds %s; station %s", on ? "on" : "off", sta_kept ? "kept on" : "only around turns");
    if (on != s_test) acts_clear(), s_next_test = s_test_end = s_full_end = s_burst_end = s_mobile_end = 0;
    s_test = on, s_sta_kept = sta_kept;
}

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

// all: every node whose place event says it can range, off or not, linked or not (test rounds: on a bench, where the
// nodes' views of who's off and linked were seen to differ for minutes, and every node must make the same list).
static int node_list_of(uint16_t *ids, bool all)
{
    int n = 0;
    for (int k = 0; k < MAX_NODES; k++) {
        const peer_t *p = &s_peer[k];
        if (!p->used || !p->place || !(p->flags & PLACE_FTM) || p->id == s_me) continue;
        if (!all && (p->off || !linked_by_other(p->id))) continue;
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

static int node_list(uint16_t *ids) { return node_list_of(ids, false); }

static void act_add_test(int64_t start, int64_t end, uint16_t peer, uint8_t role, uint8_t test)
{
    if (s_nact >= MAX_ACTS) return;
    s_act[s_nact++] = (act_t){.start = start, .end = end, .peer = peer, .role = role, .test = test};
}

static void act_add(int64_t start, int64_t end, uint16_t peer, uint8_t role) { act_add_test(start, end, peer, role, 0); }

static void acts_clear(void)
{
    for (int k = 0; k < s_nact; k++)
        if (s_act[k].state == ST_RUNNING) esp_wifi_ftm_end_session();
    s_nact = 0;
}

// The mobile and fixed nodes of a node list, and this node's place among the fixed (-1: not one).
static void split_mobile(const uint16_t *ids, int n, uint16_t *mob, int *nm, uint16_t *fix, int *nf, int *my_f)
{
    *nm = *nf = 0, *my_f = -1;
    for (int k = 0; k < n; k++) {
        const peer_t *p = peer_get(ids[k], false);
        uint8_t mode = ids[k] == s_me ? s_self_mode : p ? p->mode : PLACE_FREE;
        if (mode == PLACE_MOBILE) mob[(*nm)++] = ids[k];
        else {
            if (ids[k] == s_me) *my_f = *nf;
            fix[(*nf)++] = ids[k];
        }
    }
}

// The start of a full-round turn at t or after, clear of the mobile rounds (each len long, half-way between multiples
// of FTM_MOBILE_MS), so the two never share the radio. Every node works it out the same way.
static int64_t clear_of_mobile(int64_t t, int64_t len)
{
    if (!len) return t;
    for (;;) {
        // The latest mobile round starting before this turn (and its guard) would end.
        int64_t x = t + SESSION_MS + TURN_GUARD_MS - FTM_MOBILE_MS / 2;
        int64_t w0 = (x >= 0 ? x / FTM_MOBILE_MS : (x - FTM_MOBILE_MS + 1) / FTM_MOBILE_MS) * FTM_MOBILE_MS + FTM_MOBILE_MS / 2;
        if (t >= w0 + len + TURN_GUARD_MS) return t;
        t = w0 + len + TURN_GUARD_MS;
    }
}

// A full round from t0: every pair once. Responder j is ranged by nodes 0..j-1, each in a turn of its own. Spread:
// the turns evenly through the round (around the mobile rounds), so no node's scan or links lose a long stretch at
// once; burst ("Range now"): back to back.
static void plan_full(int64_t t0, bool burst)
{
    uint16_t ids[MAX_NODES];
    int n = node_list(ids), me = -1;
    for (int k = 0; k < n; k++)
        if (ids[k] == s_me) me = k;
    // Who's in the round and why the others aren't: every node has to work out the same list.
    char why[160];
    int w = 0;
    for (int k = 0; k < MAX_NODES && w < (int)sizeof why - 16; k++) {
        const peer_t *p = &s_peer[k];
        if (!p->used || p->id == s_me) continue;
        const char *r = !p->place ? "no place event" : !(p->flags & PLACE_FTM) ? "doesn't range" : p->off ? "off"
                      : !linked_by_other(p->id) ? "nobody links it" : "in";
        w += snprintf(why + w, sizeof why - w, " %04X %s;", p->id, r);
    }
    why[w < (int)sizeof why ? w : (int)sizeof why - 1] = 0;
    ESP_LOGI(TAG, "full round: %d in the list%s,%s", n, me < 0 ? " (not this node: ranging off)" : "", w ? why : " no others known");
    if (n < 2) return;
    int turns = n * (n - 1) / 2;
    int64_t gap = SESSION_MS, mlen = 0;
    if (!burst) {
        uint16_t mob[MAX_NODES], fix[MAX_NODES];
        int nm, nf, my_f;
        split_mobile(ids, n, mob, &nm, fix, &nf, &my_f);
        if (nm && nf) mlen = (int64_t)nm * nf * SESSION_MS + 2 * TURN_GUARD_MS;
        if (mlen && mlen + SESSION_MS + 2 * TURN_GUARD_MS >= FTM_MOBILE_MS) {
            // The mobile rounds leave no room between them: back to back, as before, the mobile rounds waiting.
            ESP_LOGW(TAG, "full round back to back: the mobile rounds (%lld ms) leave no room", (long long)mlen);
            burst = true, mlen = 0;
        } else if (FTM_ROUND_MS / turns > gap) {
            gap = FTM_ROUND_MS / turns;  // (a turn that would meet a mobile round waits for its end; the rest keep time)
        }
    }
    int mine = 0, k = 0;
    int64_t t = t0;
    for (int j = 1; j < n; j++)
        for (int i = 0; i < j; i++, k++) {
            t = clear_of_mobile(t0 + k * gap > t ? t0 + k * gap : t, mlen);
            if (j == me) act_add(t - AP_LEAD_MS, t + SESSION_MS + AP_LAG_MS, 0, ROLE_AP), mine++;
            else if (i == me) act_add(t, t + SESSION_MS, ids[j], ROLE_INIT), mine++;
            s_full_end = t + SESSION_MS + AP_LAG_MS;
            t += SESSION_MS;
        }
    if (burst) s_burst_end = s_full_end;
    ESP_LOGI(TAG, "full round: %d nodes, %d turns (%d of mine), %s every %lld ms, %lld ms", n, turns, mine,
             burst ? "back to back" : "spread", (long long)gap, (long long)(s_full_end - t0));
}

// A mobile round from t0: each mobile node in turn is the responder, ranged by every fixed node that heard it.
static void plan_mobile(int64_t t0)
{
    uint16_t ids[MAX_NODES], mob[MAX_NODES], fix[MAX_NODES];
    int n = node_list(ids), me = -1, nm, nf, my_f;
    for (int k = 0; k < n; k++)
        if (ids[k] == s_me) me = k;
    if (me < 0 || n < 2) return;
    split_mobile(ids, n, mob, &nm, fix, &nf, &my_f);
    if (!nm || !nf) return;
    s_mobile_end = t0 + (int64_t)nm * nf * SESSION_MS + AP_LAG_MS;  // (the next waits for it: every node works it out the same)
    int mine = 0;
    for (int k = 0; k < nm; k++) {
        int64_t slot = t0 + (int64_t)k * nf * SESSION_MS;
        if (mob[k] == s_me) act_add(slot - AP_LEAD_MS, slot + (int64_t)nf * SESSION_MS + AP_LAG_MS, 0, ROLE_AP), mine++;
        else if (my_f >= 0 && scan_heard_node(mob[k], MOBILE_HEARD_MS))
            act_add(slot + (int64_t)my_f * SESSION_MS, slot + (int64_t)(my_f + 1) * SESSION_MS, mob[k], ROLE_INIT), mine++;
    }
    if (mine) ESP_LOGI(TAG, "mobile round: %d nodes, %d turns of mine, %lld ms", n, mine, (long long)nm * nf * SESSION_MS);
}

// A test round from t0: each node in the list in turn is the responder for a slot (its AP up for all of it), and
// every other node ranges it, all asking at once, a set time before or after the AP comes up. Round r (t0 /
// TEST_EVERY_MS): asking ASK_MS[r % 4] after, beacons every BEACON_TU[TEST_BEACON]. Every node works out the same.
static void plan_test(int64_t t0)
{
    uint16_t ids[MAX_NODES];
    int n = node_list_of(ids, true), me = -1;
    for (int k = 0; k < n; k++)
        if (ids[k] == s_me) me = k;
    if (me < 0 || n < 2) return;
    int64_t r = t0 / TEST_EVERY_MS;
    uint8_t ask_code = (uint8_t)(r % 4), bcode = TEST_BEACON;
    int64_t ask = ASK_MS[ask_code], after = (ask > 0 ? ask : 0) + ASK_JITTER_MS[ask_code];
    int64_t turn = TEST_TURN_MS + (int64_t)(n - 2) * TEST_EACH_MS;
    int64_t slot_len = after + turn + END_GRACE_MS + 100;
    uint8_t test = (uint8_t)(1 | ask_code << 2 | bcode << 4);
    for (int j = 0; j < n; j++) {
        int64_t s = t0 + j * (slot_len + TEST_GAP_MS);
        if (j == me) act_add_test(s, s + slot_len, 0, ROLE_AP, test);
        else act_add_test(s + ask + (ASK_JITTER_MS[ask_code] ? esp_random() % (ASK_JITTER_MS[ask_code] + 1) : 0),
                          s + after + turn, ids[j], ROLE_INIT, test);
    }
    s_test_end = t0 + n * (slot_len + TEST_GAP_MS);
    char who[MAX_NODES * 5 + 1];
    for (int k = 0; k < n; k++) snprintf(who + 5 * k, 6, " %04X", ids[k]);
    ESP_LOGI(TAG, "test round at net %lld: %d nodes (%s), all at once, asking %lld ms after the AP, beacons every %u TU, "
             "slots of %lld ms, %lld ms (ask jitter %d ms)", (long long)t0, n, who + 1, (long long)ask, BEACON_TU[bcode],
             (long long)slot_len, (long long)(s_test_end - t0), ASK_JITTER_MS[ask_code]);
}

static int64_t next_boundary(int64_t net, int64_t every, int64_t offset)
{
    int64_t b = (net - offset) / every * every + offset;
    return b <= net ? b + every : b;
}

static uint16_t peer_of_mac(const uint8_t mac[6])
{
    for (int k = 0; k < MAX_NODES; k++)
        if (s_peer[k].used && memcmp(s_peer[k].mac, mac, 6) == 0) return s_peer[k].id;
    return 0;
}

// Results in, out as one range item (and kept).
static void drain(int64_t net_ms, scan_emit_fn emit)
{
    uint8_t b[SCAN_ITEM_MAX];
    int n = SCAN_ITEM_HDR;
    while (s_res_r != s_res_w && n + 5 <= SCAN_ITEM_MAX) {
        res_t r;
        taskENTER_CRITICAL(&s_mux);
        r = s_res[s_res_r++ % 8];
        taskEXIT_CRITICAL(&s_mux);
        uint16_t peer = peer_of_mac(r.mac);
        uint32_t took = 0;
        uint8_t test = 0;
        for (int k = 0; k < s_nact; k++)  // (the running one only: the same peer may have a later turn)
            if (s_act[k].role == ROLE_INIT && s_act[k].peer == peer && s_act[k].state == ST_RUNNING) {
                took = ms_now() - s_act[k].asked_ms;
                test = s_act[k].test;
                s_act[k].state = ST_DONE;
            }
        if (!peer) continue;
        slog_ftm_t lr = {.peer = peer, .status = r.status, .cm = (uint16_t)(r.cm > 0xFFFF ? 0xFFFF : r.cm),
                         .rtt_raw = (uint16_t)(r.rtt_raw > 0xFFFF ? 0xFFFF : r.rtt_raw),
                         .rtt_est = (uint16_t)(r.rtt_est > 0xFFFF ? 0xFFFF : r.rtt_est), .frames = r.frames,
                         .valid = r.valid, .rssi = r.rssi, .spread = r.spread, .ms = (uint16_t)(took > 0xFFFF ? 0xFFFF : took),
                         .test = test};
        slog_ftm(&lr);
        uint16_t cm = r.status == FTM_STATUS_SUCCESS ? (uint16_t)(r.cm > 0xFFFE ? 0xFFFE : r.cm) : 0xFFFF;
        if (cm == 0xFFFF) ESP_LOGI(TAG, "range to %04X: failed (%d)", peer, r.status);
        else ESP_LOGI(TAG, "range to %04X: %u cm (spread %u cm), %u of %u readings valid", peer, cm, r.spread * 5u, r.valid, r.frames);
        range_put(s_me, peer, cm, r.spread);
        wr16(b + n, peer);
        wr16(b + n + 2, cm);
        b[n + 4] = r.spread;
        n += 5;
    }
    if (n == SCAN_ITEM_HDR || !emit) return;
    b[0] = (uint8_t)(n - 1);
    wr16(b + 1, s_me);
    b[3] = scan_seq();
    wr16(b + 4, (uint16_t)(net_ms / 100));
    b[6] = SCAN_KIND_RANGES << 5;
    emit(b, (uint8_t)n);
}

static void run(int64_t net)
{
    // Wi-Fi only around this node's own turns: up WIFI_LEAD_MS before each, down after (kept up between turns that
    // close up, as in "Range now").
    bool wifi = s_sta_kept;  // (debug: kept started)
    for (int k = 0; k < s_nact; k++)
        if (net >= s_act[k].start - (s_act[k].test ? TEST_WIFI_LEAD_MS : WIFI_LEAD_MS) && net <= s_act[k].end + END_GRACE_MS)
            wifi = true;
    if (wifi) wifi_up();
    else wifi_down();
    bool ap = false, busy = false;
    for (int k = 0; k < s_nact; k++) {
        act_t *a = &s_act[k];
        bool in = net >= a->start && net <= a->end;
        if (net >= a->start - 50 && net <= a->end + 50 && a->state != ST_DONE) busy = true;
        if (a->role == ROLE_AP) {
            if (in) ap = true;
            continue;
        }
        if (a->state == ST_WAIT && in && s_ready) {
            const peer_t *p = peer_get(a->peer, false);
            if (!p) {
                a->state = ST_DONE;
                continue;
            }
            wifi_ftm_initiator_cfg_t c = {.channel = FTM_CHANNEL, .frm_count = FRM_COUNT, .burst_period = 0,
                                          .use_get_report_api = true};
            memcpy(c.resp_mac, p->mac, 6);
            esp_err_t err = esp_wifi_ftm_initiate_session(&c);
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "range to %04X: start: %s", a->peer, esp_err_to_name(err));
                a->state = ST_DONE;
            } else {
                a->state = ST_RUNNING;
                a->asked_ms = ms_now();
                if (a->test && net - a->start > 20) ESP_LOGW(TAG, "range to %04X: asked %lld ms late", a->peer, (long long)(net - a->start));
            }
        } else if (a->state == ST_RUNNING && net > a->end + END_GRACE_MS) {
            esp_wifi_ftm_end_session();
            ESP_LOGI(TAG, "range to %04X: no result in its turn", a->peer);
            a->state = ST_DONE;
            slog_ftm_t lr = {.peer = a->peer, .status = 0xFE, .cm = 0xFFFF, .spread = 255,
                             .ms = (uint16_t)(ms_now() - a->asked_ms), .test = a->test};
            slog_ftm(&lr);
        } else if (a->state == ST_WAIT && net > a->end) {
            a->state = ST_DONE;  // (Wi-Fi wasn't up in time)
        }
    }
    if (ap && !s_ap && s_started)
        for (int k = 0; k < s_nact; k++)
            if (s_act[k].role == ROLE_AP && net >= s_act[k].start && net <= s_act[k].end) {
                s_beacon_tu = s_act[k].test ? BEACON_TU[s_act[k].test >> 4 & 3] : 1000;
                ESP_LOGI(TAG, "AP up, %lld ms into its slot", (long long)(net - s_act[k].start));
            }
    if (ap && !s_ap && s_started) s_ap_started_ms = 0, s_ap_asked_ms = ms_now();
    ap_set(ap);
    if (s_ap_asked_ms && s_ap_started_ms) {
        ESP_LOGI(TAG, "AP started (IDF's event) %ld ms after it was asked for", (long)(s_ap_started_ms - s_ap_asked_ms));
        s_ap_asked_ms = 0;
    }
    hold_scan(busy);
    // Turns long past go (a session is ended END_GRACE_MS after its turn, so none is still running by then).
    int keep = 0;
    for (int k = 0; k < s_nact; k++)
        if (s_act[k].state == ST_RUNNING || net <= s_act[k].end + END_GRACE_MS + 1000) s_act[keep++] = s_act[k];
    s_nact = keep;
}

void ftm_set_notify_task(void *task) { s_notify = task; }

int32_t ftm_wake_in(int64_t net_ms)
{
    if (!s_inited || !s_on) return -1;
    int64_t best = INT64_MAX;
#define AT(x)                                         \
    do {                                              \
        int64_t d_ = (x) - net_ms;                    \
        if (d_ > 0 && d_ < best) best = d_;           \
    } while (0)
    // Every moment run() changes something: Wi-Fi up, the scan held, the ask or the AP, the hold let go, the
    // session's end, Wi-Fi down (its conditions are >= start and > end).
    for (int k = 0; k < s_nact; k++) {
        const act_t *a = &s_act[k];
        AT(a->start - (a->test ? TEST_WIFI_LEAD_MS : WIFI_LEAD_MS));
        AT(a->start - 50);
        AT(a->start);
        AT(a->end + 1);
        AT(a->end + 51);
        AT(a->end + END_GRACE_MS + 1);
    }
    if (s_test) AT(s_next_test - TEST_PLAN_AHEAD_MS);
    else {
        AT(s_next_full);
        AT(s_next_mobile);
        if (s_req_at) AT(s_req_at);
    }
#undef AT
    return best == INT64_MAX ? -1 : best > INT32_MAX ? INT32_MAX : (int32_t)best;
}

void ftm_tick(uint32_t now, int64_t net_ms, uint16_t me, bool allowed, scan_emit_fn emit)
{
    (void)now;
    s_me = me;
    if (!s_inited || !s_on || !allowed || !me) {
        if (s_nact || s_started) ESP_LOGI(TAG, "ranging stopped");
        acts_clear();
        ap_set(false);
        wifi_down();
        hold_scan(false);
        s_next_full = s_next_mobile = s_next_test = 0;
        s_full_end = s_burst_end = s_mobile_end = s_test_end = 0;
        return;
    }
    drain(net_ms, emit);
    if (s_test) {
        // Test rounds only (no usual ones, no "Range now").
        s_req_at = 0;
        if (!s_next_test || net_ms - s_next_test > LATE_MS) s_next_test = next_boundary(net_ms, TEST_EVERY_MS, 0);
        if (net_ms >= s_next_test - TEST_PLAN_AHEAD_MS) {
            if (s_next_test >= s_test_end) plan_test(s_next_test);  // (the last one still going: this one is skipped)
            s_next_test += TEST_EVERY_MS;
        }
        if (s_nact || s_started || s_sta_kept) run(net_ms);
        return;
    }
    if (!s_next_full || net_ms - s_next_full > LATE_MS) s_next_full = next_boundary(net_ms, FTM_ROUND_MS, 0);
    if (!s_next_mobile || net_ms - s_next_mobile > LATE_MS) s_next_mobile = next_boundary(net_ms, FTM_MOBILE_MS, FTM_MOBILE_MS / 2);
    if (s_req_at && net_ms >= s_req_at) {
        // "Range now": every pair back to back, in place of what's left of the spread round.
        if (net_ms - s_req_at <= LATE_MS) {
            acts_clear();
            plan_full(s_req_at, true);
        }
        s_req_at = 0;
    }
    if (net_ms >= s_next_full) {
        // (A round still going, longer than FTM_ROUND_MS with many nodes, or a "Range now": this one is skipped.)
        if (net_ms >= s_full_end) plan_full(s_next_full, false);
        s_next_full += FTM_ROUND_MS;
    }
    if (net_ms >= s_next_mobile) {
        if (net_ms >= s_burst_end && net_ms >= s_mobile_end) plan_mobile(s_next_mobile);  // (not during a back-to-back round)
        s_next_mobile += FTM_MOBILE_MS;
    }
    if (s_nact || s_started || s_sta_kept) run(net_ms);
}

#include "ftm.h"
#include <string.h>
#include "ble.h"
#include "slog.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"

static const char *TAG = "ftm";

// The schedule (design/map.md, "Ranging"). Every node works it out the same way from the same list of nodes,
// so it needs no messages: the list is every node whose place event says it can range, not known to be off.
#define FTM_ROUND_MS 180000   // a full round (every pair) on each multiple of this network time
#define FTM_MOBILE_MS 15000   // a mobile round half-way between multiples of this
#define SESSION_MS 2000       // one initiator's turn with one responder. For debugging: IDF starts a session about
                              // 1 s after asking (non-ASAP), then two bursts 100 ms apart. Every node must agree.
#define AP_LEAD_MS 150        // a responder's AP is up this long before its slot (clocks agree only so well)
#define AP_LAG_MS 150         // and after
#define WIFI_LEAD_MS 300      // Wi-Fi is started this long before this node's first turn in a round
#define END_GRACE_MS 300      // a session still going this long after its turn is ended
#define LATE_MS 2000          // a round's start more than this long ago (network time jumped): skipped
#define MOBILE_HEARD_MS 30000 // a mobile round: only a mobile node whose BLE advert this one heard this recently
#define FRM_COUNT 16          // FTM frames asked for per session (IDF made it 2 bursts of 8 on hardware)
#define FTM_TX_QDBM 40        // +10 dBm
#define MAX_NODES 32
#define MAX_ACTS 40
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

enum { ROLE_AP, ROLE_INIT };
enum { ST_WAIT, ST_RUNNING, ST_DONE };
typedef struct {
    int64_t start, end;
    uint32_t asked_ms;  // local ms the session was asked for
    uint16_t peer;
    uint8_t role, state;
} act_t;
static act_t s_act[MAX_ACTS];
static int s_nact;
static bool s_in_phase;
static int64_t s_phase_end, s_wifi_from, s_wifi_to;
static int64_t s_next_full, s_next_mobile, s_req_at;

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
        c.ap.beacon_interval = 1000;  // FTM doesn't need beacons: as few as allowed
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

static int node_list(uint16_t *ids)
{
    int n = 0;
    for (int k = 0; k < MAX_NODES; k++) {
        const peer_t *p = &s_peer[k];
        if (!p->used || !p->place || !(p->flags & PLACE_FTM) || p->off || p->id == s_me || !linked_by_other(p->id)) continue;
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

static void act_add(int64_t start, int64_t end, uint16_t peer, uint8_t role)
{
    if (s_nact >= MAX_ACTS) return;
    s_act[s_nact++] = (act_t){.start = start, .end = end, .peer = peer, .role = role};
}

// This node's turns in a round starting at t0 (full: every pair; else the mobile nodes').
static void plan(bool full, int64_t t0)
{
    uint16_t ids[MAX_NODES];
    int n = node_list(ids), me = -1;
    s_nact = 0;
    for (int k = 0; k < n; k++)
        if (ids[k] == s_me) me = k;
    if (full) {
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
    }
    if (me < 0 || n < 2) return;
    int64_t end = t0;
    if (full) {
        // Responder j's slot: the j nodes before it range it, one after another.
        for (int j = 1; j < n; j++) {
            int64_t slot = t0 + (int64_t)j * (j - 1) / 2 * SESSION_MS;
            if (j == me) act_add(slot - AP_LEAD_MS, slot + (int64_t)j * SESSION_MS + AP_LAG_MS, 0, ROLE_AP);
            else if (j > me) act_add(slot + (int64_t)me * SESSION_MS, slot + (int64_t)(me + 1) * SESSION_MS, ids[j], ROLE_INIT);
        }
        end = t0 + (int64_t)n * (n - 1) / 2 * SESSION_MS;
    } else {
        uint16_t mob[MAX_NODES], fix[MAX_NODES];
        int nm = 0, nf = 0, my_f = -1;
        for (int k = 0; k < n; k++) {
            const peer_t *p = peer_get(ids[k], false);
            uint8_t mode = ids[k] == s_me ? s_self_mode : p ? p->mode : PLACE_FREE;
            if (mode == PLACE_MOBILE) mob[nm++] = ids[k];
            else {
                if (ids[k] == s_me) my_f = nf;
                fix[nf++] = ids[k];
            }
        }
        if (!nm || !nf) return;
        for (int k = 0; k < nm; k++) {
            int64_t slot = t0 + (int64_t)k * nf * SESSION_MS;
            if (mob[k] == s_me) act_add(slot - AP_LEAD_MS, slot + (int64_t)nf * SESSION_MS + AP_LAG_MS, 0, ROLE_AP);
            else if (my_f >= 0 && scan_heard_node(mob[k], MOBILE_HEARD_MS))
                act_add(slot + (int64_t)my_f * SESSION_MS, slot + (int64_t)(my_f + 1) * SESSION_MS, mob[k], ROLE_INIT);
        }
        end = t0 + (int64_t)nm * nf * SESSION_MS;
    }
    if (!s_nact) return;
    s_in_phase = true;
    s_phase_end = end + AP_LAG_MS;
    s_wifi_from = INT64_MAX, s_wifi_to = 0;
    for (int k = 0; k < s_nact; k++) {
        if (s_act[k].start - WIFI_LEAD_MS < s_wifi_from) s_wifi_from = s_act[k].start - WIFI_LEAD_MS;
        if (s_act[k].end + END_GRACE_MS > s_wifi_to) s_wifi_to = s_act[k].end + END_GRACE_MS;
    }
    ESP_LOGI(TAG, "%s round: %d nodes, %d turns of mine, %lld ms", full ? "full" : "mobile", n, s_nact, (long long)(end - t0));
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
        for (int k = 0; k < s_nact; k++)
            if (s_act[k].role == ROLE_INIT && s_act[k].peer == peer) {
                if (s_act[k].state == ST_RUNNING) took = ms_now() - s_act[k].asked_ms;
                s_act[k].state = ST_DONE;
            }
        if (!peer) continue;
        slog_ftm_t lr = {.peer = peer, .status = r.status, .cm = (uint16_t)(r.cm > 0xFFFF ? 0xFFFF : r.cm),
                         .rtt_raw = (uint16_t)(r.rtt_raw > 0xFFFF ? 0xFFFF : r.rtt_raw),
                         .rtt_est = (uint16_t)(r.rtt_est > 0xFFFF ? 0xFFFF : r.rtt_est), .frames = r.frames,
                         .valid = r.valid, .rssi = r.rssi, .spread = r.spread, .ms = (uint16_t)(took > 0xFFFF ? 0xFFFF : took)};
        slog_ftm(&lr);
        uint16_t cm = r.status == FTM_STATUS_SUCCESS ? (uint16_t)(r.cm > 0xFFFE ? 0xFFFE : r.cm) : 0xFFFF;
        if (cm == 0xFFFF) ESP_LOGI(TAG, "range to %04X: failed (%d)", peer, r.status);
        else ESP_LOGI(TAG, "range to %04X: %u cm (spread %u cm)", peer, cm, r.spread * 5u);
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
    if (net >= s_wifi_from && net <= s_wifi_to) wifi_up();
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
            }
        } else if (a->state == ST_RUNNING && net > a->end + END_GRACE_MS) {
            esp_wifi_ftm_end_session();
            ESP_LOGI(TAG, "range to %04X: no result in its turn", a->peer);
            a->state = ST_DONE;
            slog_ftm_t lr = {.peer = a->peer, .status = 0xFE, .cm = 0xFFFF, .spread = 255,
                             .ms = (uint16_t)(ms_now() - a->asked_ms)};
            slog_ftm(&lr);
        } else if (a->state == ST_WAIT && net > a->end) {
            a->state = ST_DONE;  // (Wi-Fi wasn't up in time)
        }
    }
    ap_set(ap);
    hold_scan(busy);
}

void ftm_tick(uint32_t now, int64_t net_ms, uint16_t me, bool allowed, scan_emit_fn emit)
{
    (void)now;
    s_me = me;
    if (!s_inited || !s_on || !allowed || !me) {
        if (s_in_phase || s_started) ESP_LOGI(TAG, "ranging stopped");
        s_in_phase = false;
        ap_set(false);
        wifi_down();
        hold_scan(false);
        s_next_full = s_next_mobile = 0;
        return;
    }
    drain(net_ms, emit);
    if (!s_next_full || net_ms - s_next_full > LATE_MS) s_next_full = next_boundary(net_ms, FTM_ROUND_MS, 0);
    if (!s_next_mobile || net_ms - s_next_mobile > LATE_MS) s_next_mobile = next_boundary(net_ms, FTM_MOBILE_MS, FTM_MOBILE_MS / 2);
    if (!s_in_phase) {
        if (s_req_at && net_ms >= s_req_at) {
            if (net_ms - s_req_at <= LATE_MS) plan(true, s_req_at);
            s_req_at = 0;
        } else if (net_ms >= s_next_full) {
            plan(true, s_next_full);
            s_next_full += FTM_ROUND_MS;
        } else if (net_ms >= s_next_mobile) {
            plan(false, s_next_mobile);
            s_next_mobile += FTM_MOBILE_MS;
        }
    }
    if (!s_in_phase) return;
    run(net_ms);
    if (net_ms > s_phase_end) {
        s_in_phase = false;
        ap_set(false);
        wifi_down();
        hold_scan(false);
        // Rounds that came due meanwhile are skipped (the next of each is planned from now).
        s_next_full = next_boundary(net_ms, FTM_ROUND_MS, 0);
        s_next_mobile = next_boundary(net_ms, FTM_MOBILE_MS, FTM_MOBILE_MS / 2);
    }
}

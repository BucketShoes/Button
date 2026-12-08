#include "scan.h"
#include <stdlib.h>
#include <string.h>
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"

static const char *TAG = "scan";

#define DEVS 256
#define PEAK_MS 3000      // the value sent is the strongest advert in this long (the least faded)
#define CHANGE_DB 3       // a heard device is sent again when its value moved this much
#define REFRESH_MS 10000  // ... or this long after it was last sent, while still heard
#define GONE_MS 15000     // not heard this long: "gone", once (an iTag at 3.5 s has missed 4)
#define REUSE_MS 60000    // a slot unheard this long can be given to a new device
#define REUSE_MIN_MS 15000  // every slot heard more recently than REUSE_MS: the oldest, if older than this
#define NAME_TIMES 2      // a slot's name goes out in this many periods after it's taken (one may be lost)
#define NAME_RR 2         // and this many others' each period, round the devices heard in the last minute
#define ACTIVE_MS 60000

// A device this button hears. The host task (scan_seen) owns the slot's address and its readings; the game
// loop (scan_tick) owns what's been sent. Fields both write are changed inside s_mux.
typedef struct {
    uint8_t addr[6];
    uint8_t info;       // bits 0-1 address type, 2-7 kind (SK_*)
    bool used;
    int8_t peak;        // the strongest in the last PEAK_MS
    uint8_t n_win;      // adverts this period (stops at 255)
    uint8_t name_left;  // periods its name still goes out in
    uint8_t sent;       // the value last sent (0: none yet, or gone)
    uint32_t peak_ms, last_ms, sent_ms;
} dev_t;

static dev_t s_dev[DEVS];
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static volatile bool s_scanning, s_report;
static uint32_t s_period = 1000;
static uint32_t s_win_at;
static uint8_t s_seq;
static bool s_seq_set;
static int s_rr;

static uint32_t ms_now(void) { return (uint32_t)(esp_timer_get_time() / 1000); }
static inline void wr16(uint8_t *p, uint16_t v) { p[0] = v; p[1] = v >> 8; }
static inline uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }

// ---- adverts (host task) -------------------------------------------------------------

// The kind, from the AD structures (best effort).
static uint8_t kind_of(const uint8_t *d, uint8_t len, bool button)
{
    if (button) return SK_BUTTON;
    uint8_t kind = SK_UNKNOWN;
    for (int i = 0; i + 1 < len;) {
        uint8_t l = d[i], t = d[i + 1];
        if (!l || i + 1 + l > len) break;
        const uint8_t *v = d + i + 2;
        int vn = l - 1;
        if ((t == 0x08 || t == 0x09) && vn >= 4 && (v[0] | 0x20) == 'i' && (v[1] & 0xDF) == 'T' && (v[2] & 0xDF) == 'A' &&
            (v[3] & 0xDF) == 'G')
            return SK_ITAG;
        if (t == 0x02 || t == 0x03) {
            for (int k = 0; k + 1 < vn; k += 2) {
                uint16_t u = rd16(v + k);
                if (u == 0xFFE0) return SK_ITAG;
                if (u == 0xFE2C || u == 0xFE9F) kind = SK_GOOGLE;
            }
        }
        if (t == 0xFF && vn >= 2 && kind == SK_UNKNOWN) {
            uint16_t c = rd16(v);
            kind = c == 0x004C ? SK_APPLE : c == 0x0075 ? SK_SAMSUNG : c == 0x0006 ? SK_MICROSOFT : c == 0x00E0 ? SK_GOOGLE : kind;
        }
        if ((t == 0x08 || t == 0x09) && vn > 0 && kind == SK_UNKNOWN) kind = SK_NAMED;
        i += 1 + l;
    }
    return kind;
}

// A slot for a new device: a free one, else the longest unheard (if it's been long enough). -1: none.
static int slot_new(uint32_t now)
{
    int best = -1;
    uint32_t best_age = 0;
    for (int i = 0; i < DEVS; i++) {
        if (!s_dev[i].used) return i;
        uint32_t age = now - s_dev[i].last_ms;
        if (age > best_age) best_age = age, best = i;
    }
    if (best >= 0 && best_age >= REUSE_MS) return best;
    return best >= 0 && best_age >= REUSE_MIN_MS ? best : -1;
}

void scan_seen(const uint8_t addr[6], uint8_t addr_type, int8_t rssi, const uint8_t *data, uint8_t len, bool button)
{
    if (!s_scanning || rssi == 127) return;  // (127: not available)
    uint32_t now = ms_now();
    int at = -1;
    for (int i = 0; i < DEVS; i++) {
        const dev_t *d = &s_dev[i];
        if (d->used && d->addr[0] == addr[0] && d->addr[5] == addr[5] && memcmp(d->addr, addr, 6) == 0 &&
            (d->info & 3) == (addr_type & 3)) {
            at = i;
            break;
        }
    }
    uint8_t kind = kind_of(data, len, button);
    if (at < 0) {
        at = slot_new(now);
        if (at < 0) return;  // 256 devices all heard in the last 15 s: this one isn't tracked
        dev_t *d = &s_dev[at];
        taskENTER_CRITICAL(&s_mux);
        memcpy(d->addr, addr, 6);
        d->info = (uint8_t)((addr_type & 3) | kind << 2);
        d->used = true;
        d->peak = rssi;
        d->peak_ms = d->last_ms = now;
        d->n_win = 1;
        d->name_left = NAME_TIMES;
        d->sent = 0;
        taskEXIT_CRITICAL(&s_mux);
        return;
    }
    dev_t *d = &s_dev[at];
    taskENTER_CRITICAL(&s_mux);
    if (rssi >= d->peak || now - d->peak_ms >= PEAK_MS) {
        d->peak = rssi;
        d->peak_ms = now;
    }
    d->last_ms = now;
    if (d->n_win < 255) d->n_win++;
    // The kind is set once known (from unknown), or to an iTag or a button whatever it was: a device whose
    // adverts alternate between kinds doesn't send its name every period.
    uint8_t had = d->info >> 2;
    if (kind && kind != had && (!had || kind == SK_ITAG || kind == SK_BUTTON)) {
        d->info = (uint8_t)((d->info & 3) | kind << 2);
        d->name_left = NAME_TIMES;
    }
    taskEXIT_CRITICAL(&s_mux);
}

// ---- reports (game loop) ---------------------------------------------------------------

void scan_config(bool scanning, bool report, uint32_t period_ms)
{
    if (period_ms < 100) period_ms = 100;
    if (scanning != s_scanning || report != s_report || period_ms != s_period)
        ESP_LOGI(TAG, "scanning %s, reports %s every %lu ms", scanning ? "on" : "off", report ? "on" : "off",
                 (unsigned long)period_ms);
    if (!scanning && s_scanning) {
        s_scanning = false;  // (first: scan_seen stops taking adverts)
        taskENTER_CRITICAL(&s_mux);
        memset(s_dev, 0, sizeof s_dev);  // what it heard is out of date by the time it scans again
        taskEXIT_CRITICAL(&s_mux);
    }
    s_scanning = scanning;
    s_report = report;
    s_period = period_ms;
}

typedef struct {
    uint8_t b[SCAN_ITEM_MAX];
    int n, names, sent;
    uint16_t me;
    uint32_t net_ms;
    scan_emit_fn emit;
} chunk_t;

uint8_t scan_seq(void)
{
    if (!s_seq_set) {
        s_seq = (uint8_t)esp_random();  // a restart doesn't look like old reports to the others
        s_seq_set = true;
    }
    return s_seq++;
}

bool scan_heard_node(uint16_t id, uint32_t within_ms)
{
    if (!s_scanning) return true;  // (can't tell)
    uint32_t now = ms_now();
    for (int i = 0; i < DEVS; i++) {
        const dev_t *d = &s_dev[i];
        if (d->used && d->info >> 2 == SK_BUTTON && (d->addr[0] | d->addr[1] << 8) == id && now - d->last_ms < within_ms)
            return true;
    }
    return false;
}

static void chunk_flush(chunk_t *c)
{
    c->b[0] = (uint8_t)(c->n - 1);
    wr16(c->b + 1, c->me);
    c->b[3] = scan_seq();
    wr16(c->b + 4, (uint16_t)(c->net_ms / 100));
    c->b[6] = (uint8_t)c->names;
    c->emit(c->b, (uint8_t)c->n);
    c->n = SCAN_ITEM_HDR;
    c->names = 0;
    c->sent++;
}

// A name record. Names come before the entries in an item, so a full item, or one with entries, is sent first.
static void chunk_name(chunk_t *c, int i)
{
    if (c->n + SCAN_NAME_LEN > SCAN_ITEM_MAX || c->n > SCAN_ITEM_HDR + c->names * SCAN_NAME_LEN) chunk_flush(c);
    uint8_t *p = c->b + c->n;
    taskENTER_CRITICAL(&s_mux);
    p[0] = (uint8_t)i;
    p[1] = s_dev[i].info;
    memcpy(p + 2, s_dev[i].addr, 6);
    taskEXIT_CRITICAL(&s_mux);
    c->n += SCAN_NAME_LEN;
    c->names++;
}

static void chunk_entry(chunk_t *c, int i, uint8_t v)
{
    if (c->n + 2 > SCAN_ITEM_MAX) chunk_flush(c);
    c->b[c->n++] = (uint8_t)i;
    c->b[c->n++] = v;
}

void scan_tick(uint32_t now, uint32_t net_ms, uint16_t me, bool allowed, scan_emit_fn emit)
{
    if (!s_report || !s_scanning || !allowed || !me) {
        s_win_at = now;
        return;
    }
    if (now - s_win_at < s_period) return;
    s_win_at += s_period;  // keeps the beat, unless it's fallen a whole period behind
    if (now - s_win_at >= s_period) s_win_at = now;
    static chunk_t c;  // (static: the game loop is the only caller)
    c.n = SCAN_ITEM_HDR;
    c.names = c.sent = 0;
    c.me = me;
    c.net_ms = net_ms;
    c.emit = emit;

    // Names: slots just taken (or whose kind changed), then a few heard lately, round and round.
    for (int i = 0; i < DEVS; i++) {
        if (!s_dev[i].used || !s_dev[i].name_left) continue;
        taskENTER_CRITICAL(&s_mux);
        s_dev[i].name_left--;
        taskEXIT_CRITICAL(&s_mux);
        chunk_name(&c, i);
    }
    for (int k = 0, put = 0; k < DEVS && put < NAME_RR; k++) {
        s_rr = (s_rr + 1) % DEVS;
        const dev_t *d = &s_dev[s_rr];
        if (!d->used || now - d->last_ms >= ACTIVE_MS || d->name_left) continue;
        chunk_name(&c, s_rr);
        put++;
    }

    // Entries: what changed.
    for (int i = 0; i < DEVS; i++) {
        dev_t *d = &s_dev[i];
        if (!d->used) continue;
        int v = -1;
        taskENTER_CRITICAL(&s_mux);
        uint8_t n_win = d->n_win;
        d->n_win = 0;
        if (n_win) {
            int db = -d->peak;
            uint8_t val = (uint8_t)(db < 1 ? 1 : db > 127 ? 127 : db);
            if (!d->sent || abs(val - (d->sent & 0x7F)) >= CHANGE_DB || now - d->sent_ms >= REFRESH_MS)
                v = val | (n_win > 1 ? 0x80 : 0);
        } else if (d->sent && now - d->last_ms >= GONE_MS) {
            v = 0;
        }
        if (v >= 0) {
            d->sent = (uint8_t)v;
            d->sent_ms = now;
        }
        taskEXIT_CRITICAL(&s_mux);
        if (v >= 0) chunk_entry(&c, i, (uint8_t)v);
    }
    // Always at least one item a period, even empty: the others tell "nothing changed" from "not arriving".
    if (c.n > SCAN_ITEM_HDR || !c.sent) chunk_flush(&c);
}

// ---- other buttons' names --------------------------------------------------------------

#define CACHE_N 12
typedef struct {
    uint16_t origin;
    uint32_t at;  // last name taken (the oldest list goes first when there's no room)
    uint32_t have[DEVS / 32];
    uint8_t rec[DEVS][SCAN_NAME_LEN - 1];  // info, address
} cache_t;
static cache_t *s_cache[CACHE_N];

static cache_t *cache_for(uint16_t origin, uint32_t now)
{
    int free_k = -1, old_k = -1;
    for (int k = 0; k < CACHE_N; k++) {
        if (!s_cache[k]) {
            if (free_k < 0) free_k = k;
            continue;
        }
        if (s_cache[k]->origin == origin) return s_cache[k];
        if (old_k < 0 || (int32_t)(s_cache[k]->at - s_cache[old_k]->at) < 0) old_k = k;
    }
    int k = free_k >= 0 ? free_k : old_k;
    if (k < 0) return NULL;
    if (!s_cache[k]) {
        s_cache[k] = malloc(sizeof(cache_t));
        if (!s_cache[k]) {
            ESP_LOGW(TAG, "no memory for %04X's names", origin);
            return NULL;
        }
    }
    memset(s_cache[k], 0, sizeof(cache_t));
    s_cache[k]->origin = origin;
    return s_cache[k];
}

void scan_take(const uint8_t *item, uint8_t n)
{
    if (n < SCAN_ITEM_HDR || SCAN_ITEM_KIND(item) != SCAN_KIND_DEVICES || !SCAN_ITEM_NAMES(item)) return;
    int names = SCAN_ITEM_NAMES(item);
    if (SCAN_ITEM_HDR + names * SCAN_NAME_LEN > n) return;
    cache_t *c = cache_for(rd16(item + 1), ms_now());
    if (!c) return;
    c->at = ms_now();
    for (const uint8_t *p = item + SCAN_ITEM_HDR; names--; p += SCAN_NAME_LEN) {
        memcpy(c->rec[p[0]], p + 1, SCAN_NAME_LEN - 1);
        c->have[p[0] / 32] |= 1u << (p[0] % 32);
    }
}

int scan_names(int k, uint16_t me, uint16_t *origin, int *idx, uint8_t *out, int max)
{
    if (k < 0 || k > CACHE_N) return -1;
    const cache_t *c = k ? s_cache[k - 1] : NULL;
    if (k && !c) {
        *idx = DEVS;
        return 0;
    }
    *origin = k ? c->origin : me;
    int got = 0;
    for (; *idx < DEVS && got < max; (*idx)++) {
        int i = *idx;
        uint8_t *p = out + got * SCAN_NAME_LEN;
        if (k) {
            if (!(c->have[i / 32] & 1u << (i % 32))) continue;
            p[0] = (uint8_t)i;
            memcpy(p + 1, c->rec[i], SCAN_NAME_LEN - 1);
        } else {
            if (!s_dev[i].used) continue;
            taskENTER_CRITICAL(&s_mux);
            p[0] = (uint8_t)i;
            p[1] = s_dev[i].info;
            memcpy(p + 2, s_dev[i].addr, 6);
            taskEXIT_CRITICAL(&s_mux);
        }
        got++;
    }
    return got;
}

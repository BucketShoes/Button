#include "scan.h"
#include "ftm.h"
#include "ble.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"

static const char *TAG = "scan";

#define DEVS 256
#define DUP_MS 15         // adverts closer than this are one advert event (heard on two channels at a scan's switch)
#define GAP_MAX_MS 20000  // gaps longer than this say nothing about the interval
#define GAP_WIN 8         // the interval is the shortest gap in the last 8-16 (missed adverts make longer ones)
#define REUSE_MS 60000    // a slot unheard this long can be given to a new device
#define REUSE_MIN_MS 15000  // every slot heard more recently than REUSE_MS: the oldest, if older than this
#define NAME_TIMES 2      // a slot's name goes out in this many periods after it's taken (one may be lost)
#define NAME_RR 2         // and this many others' each period, round the devices heard in the last minute
#define ACTIVE_MS 60000
// Hits and misses (design/locating.md): each advert a slow device is due, its window is checked.
#define SLOW_MS 1000      // a device this slow or slower has its adverts checked one by one
#define WIN_MS 50         // a due advert's window: this much either side of when it's due (plus the 10 ms delay)
#define WIN_GROW_MS 3     // and this much more each side per advert missed since the last hit (the timing drifts)
#define MISS_MAX 30       // after this many in a row, it's not expected any more (until it's heard again)
#define LOUD_DBM (-70)    // a miss straight after a hit this loud is an error, not distance: not sent; two in a row
                          // say the interval has changed (slowed to a multiple), so it's worked out again
#define EVAL_MS 50        // windows are checked this often

// A device this button hears. The host task (scan_seen) owns the slot's address and its readings; the game
// loop (scan_tick) owns what's been sent. Fields both write are changed inside s_mux.
typedef struct {
    uint8_t addr[6];
    uint8_t info;       // bits 0-1 address type, 2-7 kind (SK_*)
    bool used;
    int8_t peak;        // the loudest this period
    uint8_t n_win;      // advert events this period (stops at 255)
    uint8_t name_left;  // periods its name still goes out in
    uint8_t iv_sent;    // the interval code last put in a name record
    uint32_t last_ms;   // last heard
    // The advert interval: the shortest gap between advert events (each is the interval plus a random 0-10 ms, so
    // the shortest is about the interval; the mean period is about 5 ms more), over the last GAP_WIN to 2 x GAP_WIN.
    uint16_t gmin, gmin_prev, iv;  // ms; iv 0: not known yet
    uint8_t gn;
    // Due adverts (slow devices: one by one; fast ones: a whole period heard nothing): when the next is due (0: not
    // expected), misses in a row, misses this period, and the last hit's RSSI.
    uint32_t due;
    uint8_t n_miss, miss_win, loud_miss;
    int8_t last_rssi;
    // For the scan log (slog.c): this span's loudest and count, and the next one's (adverts at or after the cut,
    // s_cut: the next scan-log span has begun but its record isn't written yet), and the slot's device record.
    int8_t sec_peak, nxt_peak;
    uint8_t sec_n, nxt_n;  // adverts (0: not heard; stops at 255)
    bool log_due;       // its device record is to be written (new, or its kind or name learnt)
    uint8_t name_len;
    uint16_t company;   // manufacturer data's company id (0: none seen)
    char name[8];
    uint32_t logged_ms; // its device record last written
} dev_t;

static dev_t s_dev[DEVS];
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static volatile bool s_scanning, s_report;
static uint32_t s_period = 1000;
static uint32_t s_win_at, s_rep_t, s_eval_at;
static volatile uint32_t s_cut;  // local ms the scan log's next span starts (0: none; scan_log_span)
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

// The company id and name in an advert, if it has them (kept once seen: not every advert carries them).
static void meta_of(dev_t *d, const uint8_t *p, uint8_t len)
{
    for (int i = 0; i + 1 < len;) {
        uint8_t l = p[i], t = p[i + 1];
        if (!l || i + 1 + l > len) break;
        const uint8_t *v = p + i + 2;
        int vn = l - 1;
        if (t == 0xFF && vn >= 2 && !d->company) {
            d->company = rd16(v);
            if (!d->company) d->company = 0xFFFF;  // (0 is a real id, Ericsson: kept apart from "none")
            d->log_due = true;
        }
        if ((t == 0x08 || t == 0x09) && vn > 0 && (!d->name_len || (t == 0x09 && d->name_len < vn && d->name_len < 8))) {
            int n = vn > 8 ? 8 : vn;
            memcpy(d->name, v, n);
            d->name_len = (uint8_t)n;
            d->log_due = true;
        }
        i += 1 + l;
    }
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

// ---- the debug trace (serial "a1"): every advert and every change of the scan's state, as they happen, printed over
// USB by the game loop. Too much for the network; for the PC's analysis (when adverts come against when the scan says
// it's listening). Local times in us (esp_timer); a line "N" each second ties them to network time.
#define TR_N 512
typedef struct {
    int64_t us;
    uint8_t kind;  // 'A' an advert, 'S' the scan's state
    uint8_t a, b, c;
    int8_t rssi;
    uint8_t addr[6];
} tr_t;
static tr_t s_tr[TR_N];
static uint32_t s_tr_w, s_tr_r, s_tr_lost;
static volatile bool s_tr_on;
static portMUX_TYPE s_tr_mux = portMUX_INITIALIZER_UNLOCKED;

static void tr_put(const tr_t *e)
{
    taskENTER_CRITICAL(&s_tr_mux);
    if (s_tr_w - s_tr_r < TR_N) s_tr[s_tr_w++ % TR_N] = *e;
    else s_tr_lost++;
    taskEXIT_CRITICAL(&s_tr_mux);
}

void scan_trace(bool on)
{
    if (on == s_tr_on) return;  // (asked again: nothing lost; a PC can send it every so often)
    taskENTER_CRITICAL(&s_tr_mux);
    s_tr_r = s_tr_w;
    s_tr_lost = 0;
    s_tr_on = on;
    taskEXIT_CRITICAL(&s_tr_mux);
}

void scan_trace_state(int kind, bool track, bool hold, bool listening)
{
    if (!s_tr_on) return;
    tr_t e = {.us = esp_timer_get_time(), .kind = 'S', .a = (uint8_t)kind, .b = (uint8_t)(track | hold << 1), .c = listening};
    tr_put(&e);
}

void scan_trace_drain(int64_t net_ms)
{
    static int64_t next_n;
    if (!s_tr_on) return;
    int64_t us = esp_timer_get_time();
    if (us >= next_n) {  // (local us and network ms read together)
        next_n = us + 1000000;
        printf("N %lld %lld\n", (long long)us, (long long)net_ms);
    }
    for (int k = 0; k < TR_N; k++) {  // (a pass can be a second apart in auto-off: all of it)
        tr_t e;
        uint32_t lost;
        taskENTER_CRITICAL(&s_tr_mux);
        bool any = s_tr_r != s_tr_w;
        if (any) e = s_tr[s_tr_r++ % TR_N];
        lost = s_tr_lost;
        s_tr_lost = 0;
        taskEXIT_CRITICAL(&s_tr_mux);
        if (lost) printf("D %lu\n", (unsigned long)lost);
        if (!any) break;
        if (e.kind == 'A')
            printf("A %lld %02x%02x%02x%02x%02x%02x %u %d\n", (long long)e.us, e.addr[5], e.addr[4], e.addr[3], e.addr[2],
                   e.addr[1], e.addr[0], e.a, e.rssi);
        else
            printf("S %lld %u %u %u %u\n", (long long)e.us, e.a, e.b & 1, e.b >> 1 & 1, e.c);
    }
}

void scan_seen(const uint8_t addr[6], uint8_t addr_type, int8_t rssi, const uint8_t *data, uint8_t len, bool button)
{
    if (s_tr_on) {
        tr_t e = {.us = esp_timer_get_time(), .kind = 'A', .a = addr_type, .rssi = rssi};
        memcpy(e.addr, addr, 6);
        tr_put(&e);
    }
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
        d->last_ms = now;
        d->n_win = 1;
        d->name_left = NAME_TIMES;
        d->iv_sent = 0;
        d->gmin = d->gmin_prev = d->iv = 0;
        d->gn = 0;
        d->due = 0;
        d->n_miss = d->miss_win = d->loud_miss = 0;
        d->last_rssi = rssi;
        bool nx = s_cut && (int32_t)(now - s_cut) >= 0;
        d->sec_peak = d->nxt_peak = rssi;
        d->sec_n = nx ? 0 : 1;
        d->nxt_n = nx ? 1 : 0;
        d->log_due = true;
        d->name_len = 0;
        d->company = 0;
        meta_of(d, data, len);
        taskEXIT_CRITICAL(&s_mux);
        return;
    }
    dev_t *d = &s_dev[at];
    taskENTER_CRITICAL(&s_mux);
    uint32_t gap = now - d->last_ms;
    bool same = gap < DUP_MS;  // (the same advert event again: louder counts, but not another advert)
    if (!d->n_win || rssi > d->peak) d->peak = rssi;
    d->last_ms = now;
    if (!same) {
        if (d->n_win < 255) d->n_win++;
        if (gap < GAP_MAX_MS) {
            if (!d->gmin || gap < d->gmin) d->gmin = (uint16_t)gap;
            if (++d->gn >= GAP_WIN) {
                d->gmin_prev = d->gmin;
                d->gmin = 0;
                d->gn = 0;
            }
            // (Until a whole window's been seen, the shortest so far, once there are two: provisional.)
            uint16_t m = d->gmin_prev ? (d->gmin && d->gmin < d->gmin_prev ? d->gmin : d->gmin_prev) : d->gn >= 2 ? d->gmin : 0;
            if (m) d->iv = (uint16_t)(m + 5);
        }
        // A hit: the next is due an interval from now.
        d->due = d->iv ? now + d->iv : 0;
        d->n_miss = d->loud_miss = 0;
    }
    if (!same || rssi > d->last_rssi) d->last_rssi = rssi;
    if (s_cut && (int32_t)(now - s_cut) >= 0) {  // (the scan log's next span: booked by when it came)
        if (!d->nxt_n || rssi > d->nxt_peak) d->nxt_peak = rssi;
        if (!same && d->nxt_n < 255) d->nxt_n++;
    } else {
        if (!d->sec_n || rssi > d->sec_peak) d->sec_peak = rssi;
        if (!same && d->sec_n < 255) d->sec_n++;
    }
    meta_of(d, data, len);
    // The kind is set once known (from unknown), or to an iTag or a button whatever it was: a device whose
    // adverts alternate between kinds doesn't send its name every period.
    uint8_t had = d->info >> 2;
    if (kind && kind != had && (!had || kind == SK_ITAG || kind == SK_BUTTON)) {
        d->info = (uint8_t)((d->info & 3) | kind << 2);
        d->name_left = NAME_TIMES;
        d->log_due = true;
    }
    taskEXIT_CRITICAL(&s_mux);
}

// ---- reports (game loop) ---------------------------------------------------------------

uint8_t scan_iv_code(uint32_t ms)
{
    if (!ms) return 0;
    if (ms <= 20) return 1;
    float c = 1.0f + logf((float)ms / 20.0f) / logf(1.03f) + 0.5f;
    return (uint8_t)(c > 255.0f ? 255 : c);
}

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
    uint8_t listen_pct;
    bool bitmap;  // this item's entries are a bitmap and values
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
    c->b[6] = (uint8_t)(SCAN_KIND_HITS << 5 | c->names);
    c->b[7] = (uint8_t)(c->listen_pct | (c->bitmap ? 0x80 : 0));
    c->bitmap = false;
    c->emit(c->b, (uint8_t)c->n);
    c->n = SCAN_HEARD_HDR;
    c->names = 0;
    c->sent++;
}

// A name record. Names come before the entries in an item, so a full item, or one with entries, is sent first.
static void chunk_name(chunk_t *c, int i)
{
    if (c->n + SCAN_NAME2_LEN > SCAN_ITEM_MAX || c->n > SCAN_HEARD_HDR + c->names * SCAN_NAME2_LEN) chunk_flush(c);
    uint8_t *p = c->b + c->n;
    taskENTER_CRITICAL(&s_mux);
    p[0] = (uint8_t)i;
    p[1] = s_dev[i].info;
    memcpy(p + 2, s_dev[i].addr, 6);
    uint16_t iv = s_dev[i].iv;
    taskEXIT_CRITICAL(&s_mux);
    p[8] = s_dev[i].iv_sent = scan_iv_code(iv);
    c->n += SCAN_NAME2_LEN;
    c->names++;
}

static void chunk_entry(chunk_t *c, int i, uint8_t v)
{
    if (c->n + 2 > SCAN_ITEM_MAX) chunk_flush(c);
    c->b[c->n++] = (uint8_t)i;
    c->b[c->n++] = v;
}

// Whether the scan was listening all through a..b: from its own starts and stops as they happened (ble.c); the
// radio's time on connection events and adverts isn't known, so a miss in a listened window can still be one of
// those (design/locating.md).
static bool listened(uint32_t a, uint32_t b) { return s_scanning && ble_listened_all(a, b); }

// Interval worked out again (slowed to a multiple, most likely): nothing expected until it's known.
static void iv_reset(dev_t *d)
{
    d->gmin = d->gmin_prev = d->iv = 0;
    d->gn = 0;
    d->due = 0;
    d->n_miss = d->loud_miss = 0;
}

// Closed windows of slow devices: no hit in one (a hit moves the next due time on) is a miss if the scan was
// listening all through it, otherwise unknown.
static void windows(uint32_t t)
{
    for (int i = 0; i < DEVS; i++) {
        dev_t *d = &s_dev[i];
        taskENTER_CRITICAL(&s_mux);
        if (d->used && d->due && d->iv >= SLOW_MS) {
            for (int guard = 0; guard < 4; guard++) {
                uint32_t half = WIN_MS + WIN_GROW_MS * d->n_miss, a = d->due - half, b = d->due + half + 10;
                if ((int32_t)(t - b) <= 0) break;
                d->due += d->iv;
                if (!listened(a, b)) continue;  // unknown
                if (++d->n_miss >= MISS_MAX) { d->due = 0; break; }
                if (d->last_rssi >= LOUD_DBM && d->loud_miss < 2) {
                    if (++d->loud_miss >= 2) { iv_reset(d); break; }
                    continue;
                }
                if (d->miss_win < 127) d->miss_win++;
            }
        }
        taskEXIT_CRITICAL(&s_mux);
    }
}

static int64_t s_rep_end;  // network ms the report period going now ends at (ftm_span; 0: none)
void scan_tick(uint32_t now, int64_t net, uint16_t me, bool allowed, bool listening, scan_emit_fn emit)
{
    uint32_t net_ms = (uint32_t)net;
    uint32_t t = ms_now();  // (the adverts' clock)
    if (s_scanning && t - s_eval_at >= EVAL_MS) {
        s_eval_at = t;
        windows(t);
    }
    (void)listening;
    if (!s_report || !s_scanning || !allowed || !me) {
        s_win_at = now;
        s_rep_t = t;
        s_rep_end = 0;
        return;
    }
    // From 2026-12-24 a report is the radio schedule's period (ftm_span: the network's, the same stretch of network
    // time on every node, ending at a window and starting again after it), like the scan log's records. Before
    // network time: periods on this node's clock.
    uint32_t from = s_rep_t;
    if (net >= 0) {
        int64_t a;
        if (!s_rep_end) {
            s_rep_end = ftm_span(net, &a);
            s_rep_t = t + (int32_t)(a - net);
            return;
        }
        if (net < s_rep_end) return;
        s_rep_end = ftm_span(s_rep_end, &a);  // (the schedule's next period: after a window, later)
        s_rep_t = t + (int32_t)(a - net);  // (the next one's start: after a window, later than now)
    } else {
        s_rep_end = 0;
        if (now - s_win_at < s_period) return;
        s_win_at += s_period;  // keeps the beat, unless it's fallen a whole period behind
        if (now - s_win_at >= s_period) s_win_at = now;
        s_rep_t = t;
    }
    static chunk_t c;  // (static: the game loop is the only caller)
    c.n = SCAN_HEARD_HDR;
    c.names = c.sent = 0;
    c.bitmap = false;
    c.me = me;
    c.net_ms = net_ms;
    c.emit = emit;
    // Listening: from the scan's own starts and stops in the period, on the adverts' clock.
    uint32_t lspan = (int32_t)(t - from) > 0 ? t - from : 0;
    uint32_t pct = ble_listen_ms(from, t, NULL) * 100 / (lspan ? lspan : 1);
    c.listen_pct = (uint8_t)(pct > 100 ? 100 : pct);

    // A slot whose advert interval has changed (or become known) sends its name again, with the new one.
    for (int i = 0; i < DEVS; i++) {
        dev_t *d = &s_dev[i];
        if (!d->used || d->name_left) continue;
        uint8_t code = scan_iv_code(d->iv);
        if (code && (!d->iv_sent || abs(code - d->iv_sent) >= 4)) d->name_left = 1;
    }
    // Names: slots just taken (or whose kind or interval changed), then a few heard lately, round and round.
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

    // Entries: every device with news this period: heard (its loudest, and whether more than once), or missed (how
    // many due adverts, while listening). A fast device has missed when a whole period that should have had two or
    // more of its adverts had none (unless its last was loud: then it's a sign the interval changed).
    static uint8_t ent_slot[DEVS], ent_val[DEVS];
    int ne = 0, top = -1;
    for (int i = 0; i < DEVS; i++) {
        dev_t *d = &s_dev[i];
        if (!d->used) continue;
        taskENTER_CRITICAL(&s_mux);
        uint8_t n_win = d->n_win, miss = d->miss_win;
        int8_t peak = d->peak;
        d->n_win = 0;
        d->miss_win = 0;
        if (!n_win && d->iv && d->iv < SLOW_MS && t - d->last_ms < ACTIVE_MS) {
            uint32_t expect = (lspan * c.listen_pct / 100 + d->iv / 2) / d->iv;
            if (expect >= 2) {
                if (d->last_rssi >= LOUD_DBM) {
                    if (++d->loud_miss >= 2) iv_reset(d);
                } else miss = (uint8_t)(expect > 127 ? 127 : expect);
            }
        } else if (n_win && d->iv && d->iv < SLOW_MS) d->loud_miss = 0;
        taskEXIT_CRITICAL(&s_mux);
        if (!n_win && !miss) continue;
        ent_slot[ne] = (uint8_t)i;
        ent_val[ne++] = n_win ? (uint8_t)(0x80 | (n_win > 1 ? 0x40 : 0) | scan_rssi_bin(peak)) : miss;
        top = i;
    }
    // A bitmap of the slots with news and a byte each, or a slot number and a byte each: whichever is shorter (the
    // bitmap only when it fits in this item).
    int nb = top / 8 + 1, bm_len = 1 + nb + ne;
    if (ne && bm_len < 2 * ne && c.n + bm_len <= SCAN_ITEM_MAX) {
        uint8_t *p = c.b + c.n;
        p[0] = (uint8_t)nb;
        memset(p + 1, 0, nb);
        for (int k = 0; k < ne; k++) {
            p[1 + ent_slot[k] / 8] |= (uint8_t)(1u << (ent_slot[k] % 8));
            p[1 + nb + k] = ent_val[k];
        }
        c.n += bm_len;
        c.bitmap = true;
        chunk_flush(&c);
    } else {
        for (int k = 0; k < ne; k++) chunk_entry(&c, ent_slot[k], ent_val[k]);
    }
    // Always at least one item a period, even with no news: it carries the listening time, and the others tell
    // "nothing to say" from "not arriving".
    if (c.n > SCAN_HEARD_HDR || !c.sent) chunk_flush(&c);
}

// ---- other buttons' names --------------------------------------------------------------

#define CACHE_N 12
typedef struct {
    uint16_t origin;
    uint32_t at;  // last name taken (the oldest list goes first when there's no room)
    uint32_t have[DEVS / 32];
    uint8_t rec[DEVS][SCAN_NAME2_LEN - 1];  // info, address, interval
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
    if (n < SCAN_ITEM_HDR || !SCAN_ITEM_NAMES(item)) return;
    int kind = SCAN_ITEM_KIND(item), names = SCAN_ITEM_NAMES(item);
    if (kind != SCAN_KIND_DEVICES && kind != SCAN_KIND_HEARD && kind != SCAN_KIND_HITS) return;
    bool v2 = kind != SCAN_KIND_DEVICES;
    int hdr = v2 ? SCAN_HEARD_HDR : SCAN_ITEM_HDR, len = v2 ? SCAN_NAME2_LEN : SCAN_NAME_LEN;
    if (hdr + names * len > n) return;
    cache_t *c = cache_for(rd16(item + 1), ms_now());
    if (!c) return;
    c->at = ms_now();
    for (const uint8_t *p = item + hdr; names--; p += len) {
        memcpy(c->rec[p[0]], p + 1, 7);
        c->rec[p[0]][7] = len == SCAN_NAME2_LEN ? p[8] : 0;  // (an older button's: no interval)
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
        uint8_t *p = out + got * SCAN_NAME2_LEN;
        if (k) {
            if (!(c->have[i / 32] & 1u << (i % 32))) continue;
            p[0] = (uint8_t)i;
            memcpy(p + 1, c->rec[i], SCAN_NAME2_LEN - 1);
        } else {
            if (!s_dev[i].used) continue;
            taskENTER_CRITICAL(&s_mux);
            p[0] = (uint8_t)i;
            p[1] = s_dev[i].info;
            memcpy(p + 2, s_dev[i].addr, 6);
            uint16_t iv = s_dev[i].iv;
            taskEXIT_CRITICAL(&s_mux);
            p[8] = scan_iv_code(iv);
        }
        got++;
    }
    return got;
}

// ---- the scan log (slog.c) ---------------------------------------------------------------

uint8_t scan_rssi_bin(int rssi)
{
    int r = -rssi;
    if (r < 10) r = 10;
    if (r > 100) r = 100;
    if (r < 50) return (uint8_t)((r - 10) / 2);      // 0..19: -10/-11 .. -48/-49
    if (r <= 86) return (uint8_t)(20 + (r - 50));    // 20..56: -50 .. -86
    return (uint8_t)(57 + (r - 87) / 2);              // 57..63: -87/-88 .. -99/-100
}

int scan_log_span(uint8_t *out, int max, uint32_t next_cut)
{
    // nb, the bitmap, then a byte per slot heard; values that don't fit (over ~200 devices in a span) are left out.
    // The adverts before the cut; then those since it are this span's, and next_cut is the next one's start.
    uint8_t bm[DEVS / 8] = {0}, val[DEVS];
    int nv = 0, top = -1, room = max - 1 - DEVS / 8;
    taskENTER_CRITICAL(&s_mux);
    for (int i = 0; i < DEVS; i++) {
        dev_t *d = &s_dev[i];
        if (d->sec_n) {
            if (d->used && nv < room) {
                uint8_t c = d->sec_n >= 5 ? 3 : d->sec_n >= 3 ? 2 : d->sec_n - 1;
                val[nv++] = (uint8_t)(scan_rssi_bin(d->sec_peak) << 2 | c);
                bm[i / 8] |= (uint8_t)(1u << (i % 8));
                top = i;
            }
        }
        d->sec_n = d->nxt_n;
        d->sec_peak = d->nxt_peak;
        d->nxt_n = 0;
    }
    s_cut = next_cut;
    taskEXIT_CRITICAL(&s_mux);
    int nb = top < 0 ? 0 : top / 8 + 1;
    out[0] = (uint8_t)nb;
    memcpy(out + 1, bm, nb);
    memcpy(out + 1 + nb, val, nv);
    return 1 + nb + nv;
}

void scan_log_cut(uint32_t cut)
{
    taskENTER_CRITICAL(&s_mux);
    if (!cut)  // (no span going: what came after the old cut joins this one)
        for (int i = 0; i < DEVS; i++) {
            dev_t *d = &s_dev[i];
            if (d->nxt_n && (!d->sec_n || d->nxt_peak > d->sec_peak)) d->sec_peak = d->nxt_peak;
            d->sec_n = (uint8_t)(d->sec_n + d->nxt_n < 255 ? d->sec_n + d->nxt_n : 255);
            d->nxt_n = 0;
        }
    s_cut = cut;
    taskEXIT_CRITICAL(&s_mux);
}

#define SLOT_REFRESH_MS 600000
int scan_log_slot(uint32_t now, uint8_t *out)
{
    static uint32_t refresh_at;
    static int rr;
    int at = -1;
    for (int i = 0; i < DEVS && at < 0; i++)
        if (s_dev[i].used && s_dev[i].log_due) at = i;
    if (at < 0 && now - refresh_at >= 1000) {  // one refresh a second at most
        for (int k = 0; k < DEVS && at < 0; k++) {
            int i = (rr + k) % DEVS;
            const dev_t *d = &s_dev[i];
            if (d->used && now - d->last_ms < ACTIVE_MS && now - d->logged_ms >= SLOT_REFRESH_MS) at = i;
        }
        if (at >= 0) refresh_at = now, rr = at + 1;
    }
    if (at < 0) return 0;
    dev_t *d = &s_dev[at];
    taskENTER_CRITICAL(&s_mux);
    d->log_due = false;
    d->logged_ms = now;
    out[0] = (uint8_t)at;
    out[1] = d->info;
    memcpy(out + 2, d->addr, 6);
    wr16(out + 8, d->company);
    out[10] = d->name_len;
    memcpy(out + 11, d->name, d->name_len);
    int n = 11 + d->name_len;
    uint16_t iv = d->iv;
    taskEXIT_CRITICAL(&s_mux);
    out[n++] = scan_iv_code(iv);
    return n;
}

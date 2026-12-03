#include "stats.h"
#include <string.h>
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_timer.h"

static const char *TAG = "stats";

#define WORDS (sizeof(stats_t) / 4)
_Static_assert(sizeof(stats_t) % 4 == 0, "stats_t is all u32s");

static stats_t s_cur;      // since the start (ms filled in when read)
static stats_t s_base;     // s_cur when the phone-free window started
static stats_t s_clean;    // the last finished phone-free window (valid once a phone has come)
static int64_t s_base_us;  // when the window started
static bool s_clean_ok;
static int s_phones;

// Wakes: the awake stretch is the time between two sleep entries less the sleep between them.
static DRAM_ATTR int64_t s_enter_us;
static DRAM_ATTR uint32_t s_awake_rem_us;
static DRAM_ATTR uint32_t s_slept_us;  // the sleep that ended since the last entry

void IRAM_ATTR stats_wake_exit(uint32_t slept_us)
{
    s_cur.wakes++;
    s_slept_us += slept_us;
}

void IRAM_ATTR stats_wake_enter(void)
{
    uint32_t slept_us = s_slept_us;
    s_slept_us = 0;
    int64_t t = esp_timer_get_time();
    if (s_enter_us) {
        int64_t d = t - s_enter_us - (int64_t)slept_us;
        if (d < 0) d = 0;
        uint32_t us = d > 0x7fffffff ? 0x7fffffff : (uint32_t)d;
        int b = us < 500 ? 0 : us < 1000 ? 1 : us < 2000 ? 2 : us < 5000 ? 3 : us < 10000 ? 4 : us < 20000 ? 5 : us < 50000 ? 6 : 7;
        s_cur.wake_hist[b]++;
        s_awake_rem_us += us;
        s_cur.awake_ms += s_awake_rem_us / 1000;
        s_awake_rem_us %= 1000;
    }
    s_enter_us = t;
}

void stats_frame(int kind, int type, bool rx, size_t bytes)
{
    int k = kind == STATS_KIND_BUTTON ? STATS_KIND_BUTTON : STATS_KIND_PHONE;
    s_cur.kind_frames[k][rx]++;
    s_cur.kind_bytes[k][rx] += (uint32_t)bytes;
    if (type >= 1 && type <= STATS_TYPES) {
        s_cur.type_frames[type - 1][rx]++;
        s_cur.type_bytes[type - 1][rx] += (uint32_t)bytes;
    }
}

static int64_t s_scan_us;
void stats_scan(bool start)
{
    int64_t t = esp_timer_get_time();
    if (start) {
        s_cur.scans++;
        s_scan_us = t;
    } else if (s_scan_us) {
        s_cur.scan_ms += (uint32_t)((t - s_scan_us) / 1000);
        s_scan_us = 0;
    }
}

void stats_scan_done(void) { s_cur.scans_done++; }

void stats_scan_skip(int why)
{
    if (why >= 0 && why < STATS_SKIPS) s_cur.scan_skips[why]++;
}

void stats_heal(int what)
{
    if (what >= 0 && what < STATS_HEALS) s_cur.heals[what]++;
}

// Scan chain log: u16 time in 100 ms units (wraps after 109 min), u8 step, u8 arg.
static uint8_t s_log[SCANLOG_N][4];
static uint8_t s_log_n, s_log_next;
static uint16_t now_ds(void) { return (uint16_t)(esp_timer_get_time() / 100000); }
void stats_scanlog(uint8_t ev, uint8_t arg)
{
    uint16_t t = now_ds();
    uint8_t *e = s_log[s_log_next];
    e[0] = (uint8_t)t;
    e[1] = (uint8_t)(t >> 8);
    e[2] = ev;
    e[3] = arg;
    s_log_next = (uint8_t)((s_log_next + 1) % SCANLOG_N);
    if (s_log_n < SCANLOG_N) s_log_n++;
}

void stats_connect(bool made)
{
    if (made) s_cur.connected++;
    else s_cur.connects++;
}

static void diff(stats_t *out, const stats_t *a, const stats_t *b)
{
    const uint32_t *pa = (const uint32_t *)a, *pb = (const uint32_t *)b;
    uint32_t *po = (uint32_t *)out;
    for (size_t i = 0; i < WORDS; i++) po[i] = pa[i] - pb[i];
}

void stats_phones(int n)
{
    int64_t t = esp_timer_get_time();
    if (n > 0 && s_phones == 0) {  // the window ends
        diff(&s_clean, &s_cur, &s_base);
        s_clean.ms = (uint32_t)((t - s_base_us) / 1000);
        s_clean_ok = true;
    } else if (n == 0 && s_phones > 0) {  // a new one starts
        s_base = s_cur;
        s_base_us = t;
    }
    s_phones = n;
}

size_t stats_read(uint8_t *buf, size_t max)
{
    if (max < 4 + 2 * sizeof(stats_t) + 4 + sizeof s_log) return 0;
    stats_t w, all = s_cur;
    all.ms = (uint32_t)(esp_timer_get_time() / 1000);
    if (s_phones == 0 || !s_clean_ok) {  // still in it (or none finished): what it has so far
        diff(&w, &s_cur, &s_base);
        w.ms = (uint32_t)((esp_timer_get_time() - s_base_us) / 1000);
    } else
        w = s_clean;
    buf[0] = 1;
    buf[1] = (uint8_t)WORDS;
    buf[2] = buf[3] = 0;
    memcpy(buf + 4, &w, sizeof w);
    memcpy(buf + 4 + sizeof w, &all, sizeof all);
    // Then the scan chain log: u8 count, u8 0, u16 now (100 ms units), entries oldest first.
    uint8_t *q = buf + 4 + 2 * sizeof(stats_t);
    uint16_t t = now_ds();
    q[0] = s_log_n;
    q[1] = 0;
    q[2] = (uint8_t)t;
    q[3] = (uint8_t)(t >> 8);
    for (int i = 0; i < s_log_n; i++)
        memcpy(q + 4 + 4 * i, s_log[(s_log_next + SCANLOG_N - s_log_n + i) % SCANLOG_N], 4);
    return 4 + 2 * sizeof(stats_t) + 4 + 4 * s_log_n;
}

void stats_log(uint32_t now_ms)
{
    static uint32_t next;
    static stats_t last;
    static int64_t last_us;
    if ((int32_t)(now_ms - next) < 0) return;
    next = now_ms + 60000;
    int64_t t = esp_timer_get_time();
    stats_t d;
    diff(&d, &s_cur, &last);
    uint32_t span = (uint32_t)((t - last_us) / 1000);
    last = s_cur;
    last_us = t;
    if (!span) return;
    const uint32_t *h = d.wake_hist;
    ESP_LOGI(TAG,
             "%lu s: %lu wakes, awake %lu ms (%lu/1000), lengths <.5 %lu <1 %lu <2 %lu <5 %lu <10 %lu <20 %lu <50 %lu "
             "more %lu; button tx %lu/%lu B rx %lu/%lu B; phone tx %lu/%lu B rx %lu/%lu B; scans %lu (%lu ran out), %lu ms; "
             "skipped: off %lu connecting %lu full %lu active %lu error %lu; healed %lu/%lu/%lu",
             span / 1000, d.wakes, d.awake_ms, d.awake_ms * 1000 / span, h[0], h[1], h[2], h[3], h[4], h[5], h[6], h[7],
             d.kind_frames[0][0], d.kind_bytes[0][0], d.kind_frames[0][1], d.kind_bytes[0][1], d.kind_frames[1][0],
             d.kind_bytes[1][0], d.kind_frames[1][1], d.kind_bytes[1][1], d.scans, d.scans_done, d.scan_ms, d.scan_skips[0],
             d.scan_skips[1], d.scan_skips[2], d.scan_skips[3], d.scan_skips[4], d.heals[0], d.heals[1], d.heals[2]);
}

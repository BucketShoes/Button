#include "stats.h"
#include <string.h>
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"

static const char *TAG = "stats";

#define WORDS (sizeof(stats_t) / 4)
#define DETAIL_WORDS (sizeof(stats_detail_t) / 4)
_Static_assert(sizeof(stats_t) % 4 == 0 && sizeof(stats_detail_t) % 4 == 0, "all u32s");

static stats_t s_cur;               // everything since the start (ms unused)
static stats_t s_mark;              // s_cur when the current set was entered
static stats_t s_set[STATS_SETS];   // each set's finished stretches (ms unused: s_set_us)
static int64_t s_set_us[STATS_SETS];
static int64_t s_mark_us;
static int s_which = STATS_ON;      // the set being counted into
static int s_pwr = STATS_ON, s_phones;
static bool s_usb;
static stats_detail_t s_det;
static void (*s_accrue)(void);
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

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
    if (rx) {
        s_cur.rx_frames++;
        s_cur.rx_bytes += (uint32_t)bytes;
        if (kind != STATS_KIND_BUTTON) s_cur.phone_rx_bytes += (uint32_t)bytes;
    } else {
        s_cur.tx_frames++;
        s_cur.tx_bytes += (uint32_t)bytes;
        if (kind != STATS_KIND_BUTTON) s_cur.phone_tx_bytes += (uint32_t)bytes;
    }
    if (type >= 1 && type <= STATS_TYPES) s_det.type_bytes[type - 1][rx] += (uint32_t)bytes;
}

static uint32_t s_air_rem[STATS_AIR][2];  // us not yet a whole ms
void stats_air(int cat, uint32_t tx_us, uint32_t rx_us)
{
    if (cat < 0 || cat >= STATS_AIR) return;
    uint32_t us[2] = {tx_us, rx_us};
    for (int d = 0; d < 2; d++) {
        s_air_rem[cat][d] += us[d];
        s_cur.air_ms[cat][d] += s_air_rem[cat][d] / 1000;
        s_air_rem[cat][d] %= 1000;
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
        uint32_t us = (uint32_t)(t - s_scan_us);
        s_cur.scan_ms += us / 1000;
        stats_air(AIR_SCAN, 0, us);
        s_scan_us = 0;
    }
}

void stats_scan_done(void) { s_det.scans_done++; }

void stats_scan_skip(int why)
{
    if (why >= 0 && why < STATS_SKIPS) s_det.scan_skips[why]++;
}

void stats_heal(int what)
{
    if (what >= 0 && what < STATS_HEALS) s_det.heals[what]++;
}

void stats_connect(bool made)
{
    if (made) s_det.connected++;
    else s_det.connects++;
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

static void diff(stats_t *out, const stats_t *a, const stats_t *b)
{
    const uint32_t *pa = (const uint32_t *)a, *pb = (const uint32_t *)b;
    uint32_t *po = (uint32_t *)out;
    for (size_t i = 0; i < WORDS; i++) po[i] = pa[i] - pb[i];
}

static void add(stats_t *to, const stats_t *d)
{
    uint32_t *pt = (uint32_t *)to;
    const uint32_t *pd = (const uint32_t *)d;
    for (size_t i = 0; i < WORDS; i++) pt[i] += pd[i];
}

void stats_set_accrue(void (*fn)(void)) { s_accrue = fn; }

// Moves counting to the set the state now calls for, closing the current one.
static void choose_set(void)
{
    int w = s_phones > 0 || s_usb ? STATS_ATTACHED : s_pwr;
    if (w == s_which) return;
    if (s_accrue) s_accrue();  // the schedule's airtime up to now goes to the set it was spent in
    int64_t t = esp_timer_get_time();
    taskENTER_CRITICAL(&s_mux);
    stats_t d;
    diff(&d, &s_cur, &s_mark);
    add(&s_set[s_which], &d);
    s_set_us[s_which] += t - s_mark_us;
    s_mark = s_cur;
    s_mark_us = t;
    s_which = w;
    taskEXIT_CRITICAL(&s_mux);
}

void stats_phones(int n)
{
    s_phones = n;
    choose_set();
}

void stats_power(int pwr, bool usb_host)
{
    if (pwr == s_pwr && usb_host == s_usb) return;
    s_pwr = pwr >= STATS_ON && pwr <= STATS_OFF ? pwr : STATS_ON;
    s_usb = usb_host;
    choose_set();
}

size_t stats_read(uint8_t *buf, size_t max)
{
    if (max < 4 + STATS_SETS * sizeof(stats_t)) return 0;
    if (s_accrue) s_accrue();
    stats_t out[STATS_SETS];
    int64_t t = esp_timer_get_time();
    taskENTER_CRITICAL(&s_mux);
    for (int i = 0; i < STATS_SETS; i++) {
        out[i] = s_set[i];
        int64_t us = s_set_us[i];
        if (i == s_which) {
            stats_t d;
            diff(&d, &s_cur, &s_mark);
            add(&out[i], &d);
            us += t - s_mark_us;
        }
        out[i].ms = (uint32_t)(us / 1000);
    }
    taskEXIT_CRITICAL(&s_mux);
    buf[0] = 2;
    buf[1] = (uint8_t)WORDS;
    buf[2] = STATS_SETS;
    buf[3] = 0;
    memcpy(buf + 4, out, sizeof out);
    return 4 + sizeof out;
}

size_t stats_read_detail(uint8_t *buf, size_t max)
{
    size_t n = 4 + sizeof s_det + 4 + sizeof s_log;
    if (max < n) return 0;
    buf[0] = 1;
    buf[1] = (uint8_t)DETAIL_WORDS;
    buf[2] = buf[3] = 0;
    memcpy(buf + 4, &s_det, sizeof s_det);
    uint8_t *q = buf + 4 + sizeof s_det;
    uint16_t t = now_ds();
    q[0] = s_log_n;
    q[1] = 0;
    q[2] = (uint8_t)t;
    q[3] = (uint8_t)(t >> 8);
    for (int i = 0; i < s_log_n; i++)
        memcpy(q + 4 + 4 * i, s_log[(s_log_next + SCANLOG_N - s_log_n + i) % SCANLOG_N], 4);
    return 4 + sizeof s_det + 4 + 4 * s_log_n;
}

void stats_log(uint32_t now_ms)
{
    static uint32_t next;
    static stats_t last;
    static int64_t last_us;
    if ((int32_t)(now_ms - next) < 0) return;
    next = now_ms + 60000;
    if (s_accrue) s_accrue();
    int64_t t = esp_timer_get_time();
    stats_t d;
    diff(&d, &s_cur, &last);
    uint32_t span = (uint32_t)((t - last_us) / 1000);
    last = s_cur;
    last_us = t;
    if (!span) return;
    uint32_t tx = 0, rx = 0;
    for (int c = 0; c < STATS_AIR; c++) {
        tx += d.air_ms[c][0];
        rx += d.air_ms[c][1];
    }
    static const char *const SET[] = {"on", "auto-off", "off", "phone/USB"};
    ESP_LOGI(TAG,
             "%lu s (%s): %lu wakes, awake %lu/1000; frames tx %lu (%lu B) rx %lu (%lu B); scans %lu, %lu ms; "
             "airtime est. tx %lu/1000 rx %lu/1000 (legacy %lu/%lu coded %lu/%lu links %lu/%lu data %lu/%lu scan %lu ms)",
             span / 1000, SET[s_which], d.wakes, d.awake_ms * 1000 / span, d.tx_frames, d.tx_bytes, d.rx_frames,
             d.rx_bytes, d.scans, d.scan_ms, tx * 1000 / span, rx * 1000 / span, d.air_ms[AIR_LEGACY][0],
             d.air_ms[AIR_LEGACY][1], d.air_ms[AIR_CODED][0], d.air_ms[AIR_CODED][1], d.air_ms[AIR_LINKS][0],
             d.air_ms[AIR_LINKS][1], d.air_ms[AIR_DATA][0], d.air_ms[AIR_DATA][1], d.air_ms[AIR_SCAN][1]);
}

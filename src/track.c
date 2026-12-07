#include "track.h"
#include <stdlib.h>
#include <string.h>
#include "ble.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mesh.h"

static const char *TAG = "track";

#define SECTOR 4096
#define MAGIC 0x314B5254u  // "TRK1"
#define FORMAT 1
#define SUBTYPE 0x42       // the "trackers" partition
#define HDR_FIXED 40
#define SET_MAX 100        // nodes in the set (a full set leaves new ones out: counted in s_dropped)
#define NEW_MAX 16         // nodes added per frame (more wait for the next frame they're heard in)
#define TRK_NAME_MAX 8
// A node leaves the set once the frames it has gone unheard cost as many bits ("not heard", 1 a frame) as leaving
// (its 0 byte) and coming back (its description) would: see quiet_max. With the set this full, sooner.
#define SET_FULL 80
#define QUIET_FULL 20
#define FRAC_NONE 0xFF     // (a sector header's previous fraction: none)
#define RSSI_DB_MAX 126    // sighting bytes hold 1-126 (-dBm): 127 is reserved, so 0xFF is never a sighting
#define BEHIND_FRAMES 5    // the task this far behind its frames: the run ends and a new one starts
#define JUMP_MS 500        // network time moved this far against uptime: a new sector (the same run)
#define FLAG_BUTTON 1
#define STATUS_FRAMES 60   // a status line every this many frames
#define FRAME_US ((int64_t)TRK_FRAME_MS * 1000)
#define BODY_MAX 512       // a frame's bits (at most about 490 bytes: SET_MAX, NEW_MAX new nodes)

typedef struct {
    uint8_t a[6], atype, props;
    uint16_t company, uuid16;
    uint8_t flags, name_len;
    char name[TRK_NAME_MAX];
} desc_t;

typedef struct {
    desc_t d;
    uint16_t count;  // reports this frame
    int8_t peak;
    uint16_t quiet;  // frames since it was last heard
} node_t;

// ---- shared with the host task (s_mu) ----
static SemaphoreHandle_t s_mu;
static uint8_t s_svc[16];
static node_t s_set[SET_MAX], s_new[NEW_MAX];
static int s_set_n, s_new_n;
static uint32_t s_dropped;       // reports of new nodes with no room for them
static bool s_scan_on;
static int64_t s_scan_since, s_scan_acc;  // us

static volatile bool s_want;
static volatile uint16_t s_node;
static TaskHandle_t s_task;

// ---- the task's own ----
static const esp_partition_t *s_part;
static int s_n;                  // sectors
static uint32_t s_seq, s_first;  // the newest sector's sequence (0: none), the oldest still in the ring
static bool s_open;              // a sector of the current run is open (false: the next frame starts one)
static uint32_t s_bit;           // write position in the open sector, in bits from its start (flushed + tail)
static uint32_t s_flushed;       // bytes of it in flash: each byte is written once, whole
static uint8_t s_tail, s_tail_n; // the bits after those (0-7, from the top bit), still only here
static uint32_t s_fis;           // frames in the open sector
static int64_t s_sector_off;     // network ms - uptime ms when it was opened
static int64_t s_mark_us;        // scan time since the last scan fraction (scaled by the scan duty)
static uint32_t s_mark_frames;
static bool s_running;
static uint32_t s_frames, s_bits, s_stat_dropped;  // for the status line

static int sector_of(uint32_t seq) { return (int)((seq - 1) % (uint32_t)s_n); }

static int64_t up_ms(void) { return esp_timer_get_time() / 1000; }

// Network time is an int64 the game loop writes: read until two agree (no tearing).
static int64_t net_ms(void)
{
    for (;;) {
        int64_t a = mesh_net_ms64(), b = mesh_net_ms64();
        if (b - a >= 0 && b - a < 3) return b;
    }
}

static inline void wr16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v, p[1] = (uint8_t)(v >> 8); }
static inline void wr32(uint8_t *p, uint32_t v) { wr16(p, (uint16_t)v), wr16(p + 2, (uint16_t)(v >> 16)); }
static inline void wr64(uint8_t *p, int64_t v) { wr32(p, (uint32_t)v), wr32(p + 4, (uint32_t)((uint64_t)v >> 32)); }

// ---- describing a new node ---------------------------------------------------------------

static void describe(desc_t *d, const uint8_t *p, uint8_t len)
{
    d->company = 0xFFFF;
    bool uuid_listed = false;
    for (int i = 0; i + 1 < len;) {
        int l = p[i];
        if (!l || i + 1 + l > len) break;
        uint8_t t = p[i + 1];
        const uint8_t *v = p + i + 2;
        int vn = l - 1;
        if (t == 0xFF && vn >= 2 && d->company == 0xFFFF) {
            d->company = (uint16_t)(v[0] | v[1] << 8);
        } else if ((t == 0x02 || t == 0x03) && vn >= 2 && !uuid_listed) {  // (a listed service wins over service data)
            d->uuid16 = (uint16_t)(v[0] | v[1] << 8);
            uuid_listed = true;
        } else if (t == 0x16 && vn >= 2 && !d->uuid16) {
            d->uuid16 = (uint16_t)(v[0] | v[1] << 8);
        } else if (t == 0x06 || t == 0x07) {
            for (int k = 0; k + 16 <= vn; k += 16)
                if (!memcmp(v + k, s_svc, 16)) d->flags |= FLAG_BUTTON;
        } else if ((t == 0x08 || t == 0x09) && (t == 0x09 || !d->name_len)) {
            while (vn > 0 && (v[vn - 1] == ' ' || v[vn - 1] == 0)) vn--;  // (iTags pad theirs)
            d->name_len = (uint8_t)(vn < TRK_NAME_MAX ? vn : TRK_NAME_MAX);
            memcpy(d->name, v, d->name_len);
        }
        i += 1 + l;
    }
}

static int desc_bytes(const desc_t *d, uint8_t *o)
{
    memcpy(o, d->a, 6);
    o[6] = d->atype;
    o[7] = d->props;
    wr16(o + 8, d->company);
    wr16(o + 10, d->uuid16);
    o[12] = d->flags;
    o[13] = d->name_len;
    memcpy(o + 14, d->name, d->name_len);
    return 14 + d->name_len;
}

static node_t *find(node_t *v, int n, const uint8_t a[6], uint8_t atype)
{
    for (int i = 0; i < n; i++)
        if (v[i].d.atype == atype && !memcmp(v[i].d.a, a, 6)) return &v[i];
    return NULL;
}

void track_seen(const uint8_t addr[6], uint8_t addr_type, uint8_t props, int8_t rssi, const uint8_t *data, uint8_t len)
{
    if (!s_mu || rssi == 127) return;  // (127: not available)
    xSemaphoreTake(s_mu, portMAX_DELAY);
    node_t *n = find(s_set, s_set_n, addr, addr_type);
    if (!n) n = find(s_new, s_new_n, addr, addr_type);
    if (!n && s_new_n < NEW_MAX && s_set_n + s_new_n < SET_MAX) {
        n = &s_new[s_new_n++];
        memset(n, 0, sizeof *n);
        memcpy(n->d.a, addr, 6);
        n->d.atype = addr_type;
        n->d.props = props;
        describe(&n->d, data, len);
    }
    if (n) {
        if (!n->count || rssi > n->peak) n->peak = rssi;
        if (n->count < 0xFFFF) n->count++;
    } else {
        s_dropped++;
    }
    xSemaphoreGive(s_mu);
}

void track_scan_state(bool on)
{
    if (!s_mu) return;
    xSemaphoreTake(s_mu, portMAX_DELAY);
    int64_t now = esp_timer_get_time();
    if (on && !s_scan_on) s_scan_since = now;
    if (!on && s_scan_on) s_scan_acc += now - s_scan_since;
    s_scan_on = on;
    xSemaphoreGive(s_mu);
}

// ---- writing --------------------------------------------------------------------------

typedef struct {
    uint8_t *b;
    uint32_t n, max;  // bits written; room
} bw_t;

static void put(bw_t *w, uint32_t v, int bits)
{
    for (int k = bits - 1; k >= 0; k--, w->n++)
        if (w->n < w->max && (v >> k & 1)) w->b[w->n >> 3] |= (uint8_t)(0x80 >> (w->n & 7));
}

static void put_bytes(bw_t *w, const uint8_t *p, int n)
{
    for (int i = 0; i < n; i++) put(w, p[i], 8);
}

static uint8_t sighting(const node_t *n)
{
    int db = -n->peak;
    if (db < 1) db = 1;
    if (db > RSSI_DB_MAX) db = RSSI_DB_MAX;
    return (uint8_t)((n->count > 1 ? 0x80 : 0) | db);
}

static uint8_t pct(int64_t scan_us, uint32_t frames)
{
    if (!frames) return FRAC_NONE;
    int64_t all = (int64_t)frames * FRAME_US;
    int64_t p = (scan_us * 100 + all / 2) / all;
    return (uint8_t)(p < 0 ? 0 : p > 100 ? 100 : p);
}

static bool frac_due(uint32_t i)
{
    return TRK_FRAC_PERIOD <= 11 && ((i + 1) & ((1u << TRK_FRAC_PERIOD) - 1)) == 0;
}

// Opens the next sector, its header listing the set as it was when the frame being written began.
static desc_t s_hdr_set[SET_MAX];
static int s_hdr_n;
static bool sector_open(int64_t frame_up_ms, int64_t off, bool cont, uint8_t prev_frac)
{
    static uint8_t h[HDR_FIXED + SET_MAX * (14 + TRK_NAME_MAX)];
    uint32_t seq = s_seq + 1;
    int i = sector_of(seq);
    memset(h, 0, HDR_FIXED);
    wr32(h, MAGIC);
    wr32(h + 4, seq);
    wr64(h + 8, frame_up_ms + off);
    wr64(h + 16, frame_up_ms);
    wr16(h + 24, TRK_FRAME_MS);
    h[26] = FORMAT;
    h[27] = (uint8_t)((TRK_FRAC_PERIOD <= 11 ? TRK_FRAC_PERIOD : 15) | (cont ? 0x10 : 0));
    h[28] = prev_frac;
    wr16(h + 30, TRK_SCAN_ITVL_MS);
    wr16(h + 32, TRK_SCAN_WIN_MS);
    wr16(h + 34, (uint16_t)s_hdr_n);
    wr16(h + 38, s_node);
    int len = HDR_FIXED;
    for (int k = 0; k < s_hdr_n; k++) len += desc_bytes(&s_hdr_set[k], h + len);
    wr16(h + 36, (uint16_t)len);
    if (esp_partition_erase_range(s_part, (size_t)i * SECTOR, SECTOR) != ESP_OK ||
        esp_partition_write(s_part, (size_t)i * SECTOR, h, (size_t)len) != ESP_OK) {
        ESP_LOGE(TAG, "sector %lu: flash error", (unsigned long)seq);
        return false;
    }
    s_seq = seq;
    if (seq >= s_first + (uint32_t)s_n) s_first = seq - (uint32_t)s_n + 1;  // (it reused the oldest)
    s_flushed = (uint32_t)len;
    s_tail = s_tail_n = 0;
    s_bit = s_flushed * 8;
    s_fis = 0;
    s_sector_off = off;
    return true;
}

// Appends bits to the open sector: the whole bytes go to flash (each byte once), the 0-7 left over wait in s_tail.
// A reboot loses at most those; what's in flash then ends in erased bytes, which read as nothing seen.
static bool write_bits(const uint8_t *b, uint32_t nbits)
{
    static uint8_t out[BODY_MAX + 2];
    uint32_t n = 0;
    uint16_t acc = s_tail;  // (bits from the top of the low byte)
    int an = s_tail_n;
    for (uint32_t k = 0; k < nbits; k++) {
        if (b[k >> 3] & (0x80 >> (k & 7))) acc |= (uint16_t)(0x80 >> an);
        if (++an == 8) out[n++] = (uint8_t)acc, acc = 0, an = 0;
    }
    if (n && esp_partition_write(s_part, (size_t)sector_of(s_seq) * SECTOR + s_flushed, out, n) != ESP_OK) {
        ESP_LOGE(TAG, "sector %lu: write failed", (unsigned long)s_seq);
        return false;
    }
    s_flushed += n;
    s_tail = (uint8_t)acc;
    s_tail_n = (uint8_t)an;
    s_bit = s_flushed * 8 + s_tail_n;
    return true;
}

// The open sector's last bits, as a whole byte with its unused bits 1 (erased: nothing seen), when it's done with.
static uint8_t tail_byte(void) { return (uint8_t)(s_tail | (0xFF >> s_tail_n)); }
static void tail_flush(void)
{
    if (!s_open || !s_tail_n) return;
    uint8_t b = tail_byte();
    if (esp_partition_write(s_part, (size_t)sector_of(s_seq) * SECTOR + s_flushed, &b, 1) != ESP_OK)
        ESP_LOGE(TAG, "sector %lu: write failed", (unsigned long)s_seq);
    s_flushed++;
    s_tail = s_tail_n = 0;
    s_bit = s_flushed * 8;
}

static int quiet_max(const node_t *n, int set_n)
{
    return set_n > SET_FULL ? QUIET_FULL : 8 + (14 + n->d.name_len) * 8;
}

// Closes the frame that began at frame_up_ms: what was heard, into the log, and the set brought up to date.
static void frame_close(int64_t frame_up_ms)
{
    static uint8_t body[BODY_MAX];
    memset(body, 0, sizeof body);
    bw_t w = {body, 0, BODY_MAX * 8};
    int64_t off = net_ms() - up_ms();
    bool jump = s_open && llabs(off - s_sector_off) > JUMP_MS;
    bool leave[SET_MAX];
    uint8_t nb[14 + TRK_NAME_MAX];

    xSemaphoreTake(s_mu, portMAX_DELAY);
    int64_t now = esp_timer_get_time();
    int64_t scan_us = s_scan_acc + (s_scan_on ? now - s_scan_since : 0);
    s_scan_acc = 0;
    if (s_scan_on) s_scan_since = now;
    // Heard and adding are active low (1: not heard, not adding), so erased flash reads as nothing.
    for (int i = 0; i < s_set_n; i++) {
        node_t *n = &s_set[i];
        leave[i] = false;
        if (n->count) n->quiet = 0;
        else if (++n->quiet >= quiet_max(n, s_set_n)) leave[i] = true;
        put(&w, !(n->count || leave[i]), 1);
    }
    put(&w, !s_new_n, 1);
    if (s_new_n) {
        put(&w, (uint32_t)(s_new_n - 1), 5);
        for (int j = 0; j < s_new_n; j++) {
            put_bytes(&w, nb, desc_bytes(&s_new[j].d, nb));
            put(&w, sighting(&s_new[j]), 8);
        }
    }
    for (int i = 0; i < s_set_n; i++)
        if (s_set[i].count) put(&w, sighting(&s_set[i]), 8);
        else if (leave[i]) put(&w, 0, 8);
    bool fresh = !s_open || jump || s_bit + w.n + 7 > SECTOR * 8;
    if (fresh) {
        for (int i = 0; i < s_set_n; i++) s_hdr_set[i] = s_set[i].d;
        s_hdr_n = s_set_n;
    }
    int k = 0;
    for (int i = 0; i < s_set_n; i++)
        if (!leave[i]) {
            s_set[k] = s_set[i];
            s_set[k++].count = 0;
        }
    for (int j = 0; j < s_new_n && k < SET_MAX; j++) {
        s_set[k] = s_new[j];
        s_set[k].count = 0;
        s_set[k++].quiet = 0;
    }
    s_set_n = k;
    s_new_n = 0;
    s_stat_dropped += s_dropped;
    s_dropped = 0;
    xSemaphoreGive(s_mu);

    int64_t fs = scan_us * TRK_SCAN_WIN_MS / TRK_SCAN_ITVL_MS;
    if (fresh) {
        uint8_t prev = s_open ? pct(s_mark_us, s_mark_frames) : FRAC_NONE;
        tail_flush();  // (the old sector's last bits)
        if (!sector_open(frame_up_ms, off, s_open, prev)) {
            s_open = false;
            return;
        }
        s_open = true;
        s_mark_us = 0;
        s_mark_frames = 0;
    }
    if (frac_due(s_fis)) {
        put(&w, pct(s_mark_us + fs, s_mark_frames + 1), 7);
        s_mark_us = 0;
        s_mark_frames = 0;
    } else {
        s_mark_us += fs;
        s_mark_frames++;
    }
    if (!write_bits(body, w.n)) {
        s_open = false;
        return;
    }
    s_fis++;
    s_frames++;
    s_bits += w.n;
    if (s_frames % STATUS_FRAMES == 0) {
        ESP_LOGI(TAG, "%d in the set, %lu bits/frame, %lu dropped; sector %lu at %lu/%d bytes", s_set_n,
                 (unsigned long)(s_bits / STATUS_FRAMES), (unsigned long)s_stat_dropped, (unsigned long)s_seq,
                 (unsigned long)(s_bit / 8), SECTOR);
        s_bits = s_stat_dropped = 0;
    }
}

static void run_start(void)
{
    xSemaphoreTake(s_mu, portMAX_DELAY);
    for (int i = 0; i < s_set_n; i++) s_set[i].count = 0;
    s_new_n = 0;
    s_dropped = 0;
    s_scan_acc = 0;
    s_scan_since = esp_timer_get_time();
    xSemaphoreGive(s_mu);
    s_open = false;
    s_mark_us = 0;
    s_mark_frames = 0;
    s_running = true;
}

static void run_stop(void)
{
    tail_flush();
    s_running = false;
    s_open = false;
}

// ---- download -----------------------------------------------------------------------------
// The page writes [1, u32 from] to start, [0] to stop. Notifications:
//   [0, format, u16 node, u32 oldest, u32 newest, u16 sector size, u32 sectors to send]
//   [1, u32 sequence, u16 offset, data...] each sector's bytes (trailing erased bytes left out)
//   [2, u32 open sector (0 none), u32 its bits written, i64 network ms, i64 uptime ms] the end; the open
//   sector's bits are as of when it was read.

static volatile bool s_req;
static volatile uint8_t s_req_op;
static volatile uint16_t s_req_conn;
static volatile uint32_t s_req_from;

void track_request(uint16_t conn, uint8_t op, uint32_t from)
{
    s_req_conn = conn;
    s_req_op = op;
    s_req_from = from;
    s_req = true;
    if (s_task) xTaskNotifyGive(s_task);
}

enum { DL_IDLE, DL_INFO, DL_DATA, DL_END };
static int s_dl = DL_IDLE;
static uint16_t s_dl_conn;
static uint32_t s_dl_seq, s_dl_len, s_dl_off, s_dl_end_bit, s_dl_open;
static uint8_t s_sec[SECTOR];

// Reads the sector s_dl_seq (or the next one still there) into s_sec. False past the newest.
static bool dl_load(void)
{
    for (; s_dl_seq && s_dl_seq <= s_seq; s_dl_seq++) {
        if (s_dl_seq < s_first) s_dl_seq = s_first;
        if (esp_partition_read(s_part, (size_t)sector_of(s_dl_seq) * SECTOR, s_sec, SECTOR) != ESP_OK) continue;
        uint32_t m, q;
        memcpy(&m, s_sec, 4);
        memcpy(&q, s_sec + 4, 4);
        if (m != MAGIC || q != s_dl_seq) continue;
        if (s_dl_seq == s_seq && s_open) {  // (up to what's flushed, then the bits still here)
            s_dl_len = s_flushed;
            if (s_tail_n) s_sec[s_dl_len++] = tail_byte();
            s_dl_open = s_seq;
            s_dl_end_bit = s_bit;
        } else {
            s_dl_len = SECTOR;
            while (s_dl_len > HDR_FIXED && s_sec[s_dl_len - 1] == 0xFF) s_dl_len--;
        }
        s_dl_off = 0;
        return true;
    }
    return false;
}

static void pump(void)
{
    if (s_req) {
        s_req = false;
        if (s_req_op == 1 && s_part) {
            s_dl = DL_INFO;
            s_dl_conn = s_req_conn;
            s_dl_seq = s_req_from > s_first ? s_req_from : s_first;
            s_dl_open = s_dl_end_bit = 0;
            ESP_LOGI(TAG, "download to conn %d from sector %lu", s_dl_conn, (unsigned long)s_dl_seq);
        } else {
            s_dl = DL_IDLE;
        }
    }
    static uint8_t m[256];
    for (int k = 0; k < 8 && s_dl != DL_IDLE; k++) {
        size_t n = 0, chunk = ble_log_chunk_max(s_dl_conn);
        if (chunk > sizeof m) chunk = sizeof m;
        if (s_dl == DL_INFO) {
            uint32_t todo = s_seq >= s_dl_seq && s_dl_seq ? s_seq - s_dl_seq + 1 : 0;
            m[0] = 0;
            m[1] = FORMAT;
            wr16(m + 2, s_node);
            wr32(m + 4, s_seq ? s_first : 0);
            wr32(m + 8, s_seq);
            wr16(m + 12, SECTOR);
            wr32(m + 14, todo);
            n = 18;
        } else if (s_dl == DL_DATA) {
            if (s_dl_off >= s_dl_len) {
                s_dl_seq++;
                if (!dl_load()) {
                    s_dl = DL_END;
                    k--;
                    continue;
                }
            }
            size_t c = chunk - 7;
            if (c > s_dl_len - s_dl_off) c = s_dl_len - s_dl_off;
            m[0] = 1;
            wr32(m + 1, s_dl_seq);
            wr16(m + 5, (uint16_t)s_dl_off);
            memcpy(m + 7, s_sec + s_dl_off, c);
            n = 7 + c;
        } else {
            m[0] = 2;
            wr32(m + 1, s_dl_open);
            wr32(m + 5, s_dl_end_bit);
            wr64(m + 9, net_ms());
            wr64(m + 17, up_ms());
            n = 25;
        }
        int rc = ble_log_notify(s_dl_conn, m, n);
        if (rc > 0) return;  // busy: again shortly
        if (rc < 0) {
            ESP_LOGW(TAG, "download: link gone");
            s_dl = DL_IDLE;
            return;
        }
        if (s_dl == DL_INFO) {
            s_dl = DL_DATA;
            s_dl_len = s_dl_off = 0;  // (the first pass loads s_dl_seq itself)
            s_dl_seq--;
        } else if (s_dl == DL_DATA) {
            s_dl_off += n - 7;
        } else {
            ESP_LOGI(TAG, "download done");
            s_dl = DL_IDLE;
        }
    }
}

// ---- the task -----------------------------------------------------------------------------

static void task(void *arg)
{
    int64_t next = 0, frame_ms = 0;  // the next frame boundary (uptime us); the open frame's start (uptime ms)
    for (;;) {
        int64_t now = esp_timer_get_time();
        TickType_t wait = portMAX_DELAY;
        if (s_running) wait = next > now ? pdMS_TO_TICKS((next - now + 999) / 1000) : 0;
        if (s_dl != DL_IDLE && wait > pdMS_TO_TICKS(10)) wait = pdMS_TO_TICKS(10);
        if (wait) ulTaskNotifyTake(pdTRUE, wait);
        now = esp_timer_get_time();
        if (s_part && s_want && !s_running) {
            run_start();
            frame_ms = now / 1000;
            next = now + FRAME_US;
            ESP_LOGI(TAG, "logging");
        } else if (!s_want && s_running) {
            run_stop();
            ESP_LOGI(TAG, "logging stopped (sector %lu)", (unsigned long)s_seq);
        }
        if (s_running && now >= next) {
            if (now - next > BEHIND_FRAMES * FRAME_US) {
                ESP_LOGW(TAG, "%lld ms behind: a new run", (long long)((now - next) / 1000));
                run_stop();
                run_start();
                frame_ms = now / 1000;
                next = now + FRAME_US;
            } else {
                frame_close(frame_ms);
                frame_ms += TRK_FRAME_MS;
                next += FRAME_US;
            }
        }
        pump();
    }
}

// ---- start ------------------------------------------------------------------------------

void track_set_on(bool on)
{
    if (on == s_want) return;
    s_want = on;
    if (s_task) xTaskNotifyGive(s_task);
}

void track_set_node(uint16_t node_id) { s_node = node_id; }

void track_init(const uint8_t svc_uuid[16])
{
    memcpy(s_svc, svc_uuid, 16);
    s_part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, (esp_partition_subtype_t)SUBTYPE, "trackers");
    if (!s_part) {
        ESP_LOGW(TAG, "no trackers partition (old partition table?): not logging");
        return;
    }
    s_n = (int)(s_part->size / SECTOR);
    uint32_t newest = 0;
    for (int i = 0; i < s_n; i++) {
        uint32_t h[2];
        if (esp_partition_read(s_part, (size_t)i * SECTOR, h, sizeof h) != ESP_OK) continue;
        if (h[0] == MAGIC && h[1] && h[1] != 0xFFFFFFFFu && sector_of(h[1]) == i && h[1] > newest) newest = h[1];
    }
    s_seq = newest;
    s_first = newest ? newest : 1;
    while (s_first > 1 && newest - (s_first - 1) < (uint32_t)s_n) {
        uint32_t h[2];
        if (esp_partition_read(s_part, (size_t)sector_of(s_first - 1) * SECTOR, h, sizeof h) != ESP_OK) break;
        if (h[0] != MAGIC || h[1] != s_first - 1) break;
        s_first--;
    }
    ESP_LOGI(TAG, "%d sectors, %lu in use (%lu..%lu)", s_n, (unsigned long)(newest ? newest - s_first + 1 : 0),
             (unsigned long)s_first, (unsigned long)newest);
    s_mu = xSemaphoreCreateMutex();
    xTaskCreate(task, "track", 4096, NULL, 3, &s_task);
}

#include "slog.h"
#include <string.h>
#include "ble.h"
#include "config.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "esp_timer.h"
#include "mesh.h"
#include "scan.h"
#include "ftm.h"

static const char *TAG = "slog";

// The ring: 4 KB sectors, each starting with a header, then records. A sector is erased just before it's used.
// After a start, writing goes on in a new sector (the last one's tail is left unused).
#define SUBTYPE 0x42
#define SECTOR 4096
#define MAX_SECTORS 1024
#define MAGIC 0x31474C53u   // "SLG1"
#define HDR_LEN 24          // u32 magic, u32 seq, u32 epoch, u16 node, u8 version, u8 0, i64 network ms (-1: none)
                            // at its start (version 3 on; 16 bytes before)
#define VERSION 3  // (3 from 2026-12-24: the header's time, SYNC for TIME, slog_ftm_t without its time: slog.h)
#define BUF 256             // records gathered in RAM, written when this full (or every FLUSH_MS)
#define FLUSH_MS 5000
#define LINKS_MS 60000
#define NO_SEQ 0xFFFFFFFFu

static const esp_partition_t *s_part;
static int s_n;                         // sectors
static uint32_t s_seq_of[MAX_SECTORS];  // each sector's seq (NO_SEQ: none, or another epoch)
static int s_cur = -1;                  // the sector being written
static int s_off;                       // bytes in it on flash
static uint32_t s_seq, s_epoch;
static uint8_t s_buf[BUF];
static int s_buf_n;
static uint32_t s_flush_at, s_links_at;
static uint32_t s_from_l, s_bound_l;    // local ms (esp_timer) of the span going now's start and end
static int64_t s_t_next;                // network ms a reader takes the next SPAN record to start at (0: a SYNC first)
static uint16_t s_sync_sum;             // the schedule (ftm_sched_sum) the last SYNC gave
static int64_t s_from, s_bound;         // network ms the scan-log span going now started and ends at (ftm_span)
static bool s_on;

static inline void wr16(uint8_t *p, uint16_t v) { p[0] = v; p[1] = v >> 8; }
static inline void wr32(uint8_t *p, uint32_t v) { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }
static inline uint32_t rd32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

static bool s_batt_ok = true;
void slog_flush(void)
{
    if (!s_part || s_cur < 0 || !s_buf_n || !s_batt_ok) return;
    esp_err_t err = esp_partition_write(s_part, (size_t)s_cur * SECTOR + s_off, s_buf, s_buf_n);
    if (err != ESP_OK) ESP_LOGW(TAG, "write: %s", esp_err_to_name(err));
    s_off += s_buf_n;
    s_buf_n = 0;
}

static bool new_sector(void)
{
    slog_flush();
    int next = (s_cur + 1) % s_n;
    esp_err_t err = esp_partition_erase_range(s_part, (size_t)next * SECTOR, SECTOR);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "erase: %s", esp_err_to_name(err));
        return false;
    }
    uint8_t h[HDR_LEN] = {0};
    wr32(h, MAGIC);
    wr32(h + 4, ++s_seq);
    wr32(h + 8, s_epoch);
    wr16(h + 12, mesh_id());
    h[14] = VERSION;
    int64_t net = mesh_net_ms64();
    wr32(h + 16, (uint32_t)net);
    wr32(h + 20, (uint32_t)((uint64_t)net >> 32));
    err = esp_partition_write(s_part, (size_t)next * SECTOR, h, HDR_LEN);
    if (err != ESP_OK) ESP_LOGW(TAG, "header: %s", esp_err_to_name(err));
    s_cur = next;
    s_off = HDR_LEN;
    s_seq_of[next] = s_seq;
    s_t_next = 0;  // (the sector's first span record has a SYNC before it, so it can be read on its own)
    return true;
}

static void put(uint8_t type, const uint8_t *pl, int n)
{
    if (!s_on || !s_part || n > 253) return;
    if (s_cur < 0 || s_off + s_buf_n + 2 + n > SECTOR) {
        if (!new_sector()) return;
    }
    if (s_buf_n + 2 + n > BUF) slog_flush();
    s_buf[s_buf_n++] = type;
    s_buf[s_buf_n++] = (uint8_t)n;
    memcpy(s_buf + s_buf_n, pl, n);
    s_buf_n += n;
}

static void put_sync(int64_t net_ms)
{
    uint8_t b[12];
    wr32(b, (uint32_t)net_ms);
    ftm_sync(b + 4);
    put(SLOG_SYNC, b, sizeof b);
    s_sync_sum = ftm_sched_sum();
}

void slog_init(void)
{
    if (s_part) return;
    s_part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, (esp_partition_subtype_t)SUBTYPE, "scanlog");
    if (!s_part) {
        ESP_LOGW(TAG, "no scanlog partition: not logging");
        return;
    }
    s_n = (int)(s_part->size / SECTOR);
    if (s_n > MAX_SECTORS) s_n = MAX_SECTORS;
    config_blob_load("slogep", &s_epoch, sizeof s_epoch);
    // Where it got to: the sector with the newest seq (any epoch: seqs only go up).
    int newest = -1, used = 0;
    uint32_t top = 0;
    for (int k = 0; k < s_n; k++) {
        uint8_t h[HDR_LEN];
        s_seq_of[k] = NO_SEQ;
        if (esp_partition_read(s_part, (size_t)k * SECTOR, h, HDR_LEN) != ESP_OK || rd32(h) != MAGIC) continue;
        uint32_t seq = rd32(h + 4);
        if (newest < 0 || seq > top) top = seq, newest = k;
        if (rd32(h + 8) == s_epoch) s_seq_of[k] = seq, used++;
    }
    s_seq = top;
    s_cur = newest;  // (writing starts in the sector after it)
    s_off = SECTOR;
    ESP_LOGI(TAG, "%d sectors of %d in this log (epoch %lu), newest seq %lu", used, s_n, (unsigned long)s_epoch,
             (unsigned long)s_seq);
}

void slog_erase(void)
{
    if (!s_part) return;
    slog_flush();
    s_epoch++;
    config_blob_save("slogep", &s_epoch, sizeof s_epoch);
    for (int k = 0; k < s_n; k++) s_seq_of[k] = NO_SEQ;
    s_off = SECTOR;  // (a new sector for the new epoch)
    ESP_LOGI(TAG, "log erased (epoch %lu)", (unsigned long)s_epoch);
}

void slog_ftm(const slog_ftm_t *r) { put(SLOG_FTM, (const uint8_t *)r, sizeof *r); }
void slog_frames(const uint8_t *b, int n) { put(SLOG_FRAMES, b, n); }

void slog_tick(uint32_t now, int64_t net_ms, bool allowed, bool battery_ok)
{
    s_batt_ok = battery_ok;
    if (!battery_ok) s_buf_n = 0;  // dead or overdischarged: what's buffered is dropped, not written
    if (!allowed || !battery_ok) {
        if (s_on) slog_flush();
        if (s_on) scan_log_cut(0);
        s_on = false;
        s_bound = 0;
        return;
    }
    if (!s_on) {
        s_on = true;
        s_t_next = 0;
        s_links_at = now;
    }
    // Each SPAN record is a span of the radio schedule (ftm_span: a tracker period, or the mesh scan when it has time
    // of its own; windows are gaps), the first after starting part of one. A reader works out where each is from
    // the SYNC before it and the schedule: a SYNC comes first whenever a record isn't the schedule's next span after
    // the last one (one skipped, a start, the schedule or the clock changed). What's in it is booked by when it
    // happened, not by this pass: the adverts by when they came (scan.c, against the cut: the span's end on the
    // local clock), the listening from the scan's own starts and stops (ble.c). The record is written at the first
    // pass after its end.
    uint32_t tl = (uint32_t)(esp_timer_get_time() / 1000);
    if (!s_bound) {
        int64_t a;
        s_bound = ftm_span(net_ms, &a);
        s_from = a > net_ms ? a : net_ms;
        s_from_l = tl + (uint32_t)(s_from - net_ms);
        s_bound_l = tl + (uint32_t)(s_bound - net_ms);
        scan_log_cut(s_bound_l);
    }
    for (int it = 0; it < 4 && net_ms >= s_bound; it++) {
        int64_t start = s_from, a;
        uint32_t from = s_from_l, to = s_bound_l;
        int64_t e = ftm_span(s_bound, &a);  // (the schedule's next span: after a window, later)
        s_from = a, s_bound = e;
        s_from_l = tl + (uint32_t)(a - net_ms);
        s_bound_l = tl + (uint32_t)(e - net_ms);
        uint32_t span = to - from;
        // A slot's device first, so a reader knows it before its readings.
        uint8_t b[256];
        for (int k = 0; k < 8; k++) {
            int n = scan_log_slot(now, b);
            if (!n) break;
            put(SLOG_SLOT, b, n);
        }
        int pct = (int)(ble_listen_ms(from, to, NULL) * 100 / (span ? span : 1));
        b[0] = (uint8_t)(pct > 100 ? 100 : pct);  // (never 0xFF: a byte that isn't erased flash)
        int n = scan_log_span(b + 1, (int)sizeof b - 1, s_bound_l);
        if (b[0] || n > 1) {
            if (s_t_next != start || s_sync_sum != ftm_sched_sum()) put_sync(start);
            put(SLOG_SPAN, b, 1 + n);
            s_t_next = a;
        }
    }
    if (now - s_links_at >= LINKS_MS) {
        s_links_at = now;
        uint16_t ids[MESH_MAX_NEIGHBOURS];
        int8_t rssi[MESH_MAX_NEIGHBOURS];
        uint8_t phy[MESH_MAX_NEIGHBOURS];
        int n = mesh_neighbours(ids, rssi, phy);
        uint8_t b[4 * MESH_MAX_NEIGHBOURS];
        for (int k = 0; k < n; k++) {
            wr16(b + 4 * k, ids[k]);
            b[4 * k + 2] = (uint8_t)rssi[k];
            b[4 * k + 3] = phy[k];
        }
        if (n) put(SLOG_LINKS, b, 4 * n);
    }
    if (now - s_flush_at >= FLUSH_MS) {
        s_flush_at = now;
        slog_flush();
    }
}

int slog_info(uint8_t *out)
{
    slog_flush();
    uint32_t lo = NO_SEQ, hi = 0;
    int used = 0;
    for (int k = 0; k < s_n; k++) {
        if (s_seq_of[k] == NO_SEQ) continue;
        used++;
        if (s_seq_of[k] < lo) lo = s_seq_of[k];
        if (s_seq_of[k] > hi) hi = s_seq_of[k];
    }
    wr32(out, s_epoch);
    wr32(out + 4, used ? lo : 0);
    wr32(out + 8, hi);
    wr16(out + 12, (uint16_t)used);
    wr32(out + 14, s_part ? (uint32_t)s_part->size : 0);
    return 18;
}

int slog_next(uint32_t after, uint32_t *seq)
{
    int best = -1;
    for (int k = 0; k < s_n; k++) {
        uint32_t q = s_seq_of[k];
        if (q == NO_SEQ || q <= after) continue;
        if (best < 0 || q < s_seq_of[best]) best = k;
    }
    if (best >= 0) *seq = s_seq_of[best];
    return best;
}

int slog_used(int sector)
{
    if (!s_part || sector < 0 || sector >= s_n) return 0;
    if (sector == s_cur) {
        slog_flush();
        return s_off;
    }
    // Walk the records to the first erased type byte.
    static uint8_t b[SECTOR];
    if (esp_partition_read(s_part, (size_t)sector * SECTOR, b, SECTOR) != ESP_OK) return 0;
    int p = HDR_LEN;
    while (p + 2 <= SECTOR && b[p] != 0xFF && p + 2 + b[p + 1] <= SECTOR) p += 2 + b[p + 1];
    return p;
}

int slog_read(int sector, int off, uint8_t *out, int max)
{
    if (!s_part || sector < 0 || sector >= s_n || off < 0 || off >= SECTOR || max <= 0) return 0;
    if (max > SECTOR - off) max = SECTOR - off;
    return esp_partition_read(s_part, (size_t)sector * SECTOR + off, out, max) == ESP_OK ? max : 0;
}

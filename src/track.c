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

// design/tracker-log.md has the format; the names here follow it.
#define SECTOR 4096
#define FRAME_MS 1000
#define RATE 1               // the header's frame rate: one frame a second
#define FRAC_P 8             // a scan fraction every 2^8 frames
#define LOOKBACK 16          // N: a definition holds for this many sectors
#define DROP_MS 10000        // a node leaves the set after this long unheard
#define ENTRIES_MAX 16       // entries (adds and refreshes) per frame
#define NODES 1024           // the node table
#define PRUNE_FIXED_MS (15 * 60 * 1000)
#define PRUNE_ROT_MS (5 * 60 * 1000)
#define NET_JUMP_MS (5 * 60 * 1000)
#define IDX_FIRST 256        // 0-255: enrolled (later)
#define IDX_LAST 65534       // 0xFFFF is never issued
#define TRK_COMPANY 1        // definitions carry a company id (header bit 6)
#define TRK_NAMES 0          // definitions carry a name (header bit 7)
#define TRK_NAME_MAX 8

// Header flags (byte 19, above the scan fraction period) and flags2 (byte 20).
#define FL_RUN 0x10
#define FL_NETJUMP 0x20
#define FL_COMPANY 0x40
#define FL_NAMES 0x80
#define FL2_RENUMBERED 0x01
#define HDR_FIXED 24  // up to and including the set count

// Node flags.
#define N_USED 0x01
#define N_RANDOM 0x02  // address type random (TxAdd)
#define N_ROT 0x04     // a rotating address (random, top bits not 11)
#define N_SET 0x08     // in the set
#define N_QUEUED 0x10  // waiting in the entry queue
#define NONE 0xFFFF

typedef struct {
    uint8_t addr[6];
    uint8_t flags;
    uint8_t props;     // connectable, scannable, directed, legacy (4 bits, as written)
    uint16_t idx;      // 0xFFFF: none yet (only while a renumbering is due)
    uint16_t company;  // 0xFFFF none
    uint16_t next;     // hash chain
    uint8_t peak;      // the best RSSI as -dBm since it was last written (0: not heard)
    uint8_t cnt;       // reports since then (saturating)
    uint32_t heard;    // local ms, low 32 bits
    uint32_t def_seq;  // the sector it was last defined in (0: needs a definition)
#if TRK_NAMES
    uint8_t name_len;
    char name[TRK_NAME_MAX];
#endif
} node_t;

static node_t s_n[NODES];
static uint16_t s_hash[NODES];
static uint16_t s_used;
static uint16_t s_set[NODES], s_set_n;
static uint16_t s_q[NODES], s_qh, s_qn;  // the entry queue (a ring of node numbers)
static uint32_t s_next_idx = IDX_FIRST;
static bool s_renumber;
static SemaphoreHandle_t s_mu;
static TaskHandle_t s_task;

// Flash.
static const esp_partition_t *s_part;
static uint32_t s_nsec;
static uint32_t s_newest, s_oldest;  // sequences in the ring (0: none)
static bool s_open;                  // s_newest is being written (a run is on)
static uint8_t s_sec[SECTOR];        // the open sector, as written so far (unwritten: ones)
static uint32_t s_bitpos, s_flushed; // bits used; bytes on flash
static int64_t s_sec_off;            // the open sector's network offset
static uint8_t s_frm[2048];          // a frame being built

// The run.
static volatile bool s_want;
static bool s_running;
static int64_t s_next_end;  // local ms: the end of the frame being gathered
static uint32_t s_since_frac;
static uint8_t s_pend, s_pend2;  // flags for the next sector (it starts at the next frame)
static uint32_t s_dropped;       // adverts not taken (node table full)

// The scan fraction (local us).
static bool s_scan_on;
static int64_t s_scan_since, s_scan_acc, s_frac_from;

// Readout.
static uint16_t s_rd_conn = NONE;
static uint8_t s_rd_op;
static uint32_t s_rd_seq, s_rd_off, s_rd_from;
static bool s_rd_start, s_rd_ended;

static int64_t now_ms(void) { return esp_timer_get_time() / 1000; }
static uint32_t slot_of(uint32_t seq) { return (seq - 1) % s_nsec; }

// ---- bits --------------------------------------------------------------------------

typedef struct {
    uint8_t *b;
    uint32_t pos, cap;  // bits
} bw_t;

// n bits of v, MSB first, over a buffer of ones (only the zeros are written).
static void put(bw_t *w, uint32_t v, int n)
{
    for (int i = n - 1; i >= 0; i--, w->pos++)
        if (w->pos < w->cap && !((v >> i) & 1)) w->b[w->pos >> 3] &= (uint8_t) ~(0x80u >> (w->pos & 7));
}
static void pad(bw_t *w) { w->pos = (w->pos + 7) & ~7u; }

static void put_def(bw_t *w, const node_t *n)
{
    for (int i = 0; i < 6; i++) put(w, n->addr[i], 8);
    put(w, (n->flags & N_RANDOM) ? 1 : 0, 1);
    put(w, n->props, 4);
#if TRK_COMPANY
    put(w, n->company, 16);
#endif
#if TRK_NAMES
    put(w, n->name_len, 4);
    for (int i = 0; i < n->name_len; i++) put(w, (uint8_t)n->name[i], 8);
#endif
}

static uint8_t sighting(const node_t *n) { return (uint8_t)((n->cnt > 1 ? 0x80 : 0) | n->peak); }

// ---- the node table (under s_mu) ---------------------------------------------------

static uint16_t hash(const uint8_t *a, bool random)
{
    return (uint16_t)((a[0] | a[1] << 8) ^ (a[2] << 2) ^ (a[3] << 5) ^ (a[4] << 1) ^ a[5] ^ (random ? 0x155 : 0)) % NODES;
}

static int node_find(const uint8_t *a, bool random)
{
    for (uint16_t i = s_hash[hash(a, random)]; i != NONE; i = s_n[i].next)
        if (!memcmp(s_n[i].addr, a, 6) && !(s_n[i].flags & N_RANDOM) == !random) return i;
    return -1;
}

static void node_free(int i)
{
    uint16_t *p = &s_hash[hash(s_n[i].addr, s_n[i].flags & N_RANDOM)];
    while (*p != NONE && *p != i) p = &s_n[*p].next;
    if (*p == i) *p = s_n[i].next;
    s_n[i].flags = 0;
    s_used--;
}

static int node_new(const uint8_t *a, bool random, uint32_t now)
{
    int pick = -1;
    if (s_used < NODES) {
        for (int i = 0; i < NODES && pick < 0; i++)
            if (!(s_n[i].flags & N_USED)) pick = i;
    } else {  // full: the longest unheard that isn't in the set or waiting
        uint32_t age = 0;
        for (int i = 0; i < NODES; i++) {
            if (s_n[i].flags & (N_SET | N_QUEUED)) continue;
            uint32_t g = now - s_n[i].heard;
            if (pick < 0 || g > age) pick = i, age = g;
        }
        if (pick < 0) return -1;
        node_free(pick);
    }
    node_t *n = &s_n[pick];
    memset(n, 0, sizeof *n);
    memcpy(n->addr, a, 6);
    n->flags = N_USED | (random ? N_RANDOM : 0) | (random && (a[5] >> 6) != 3 ? N_ROT : 0);
    n->company = 0xFFFF;
    if (s_next_idx <= IDX_LAST) n->idx = (uint16_t)s_next_idx++;
    else n->idx = NONE, s_renumber = true;
    uint16_t h = hash(a, random);
    n->next = s_hash[h];
    s_hash[h] = (uint16_t)pick;
    s_used++;
    return pick;
}

static void q_push(int i, bool front)
{
    if (s_qn >= NODES) return;
    if (front) {
        s_qh = (uint16_t)((s_qh + NODES - 1) % NODES);
        s_q[s_qh] = (uint16_t)i;
    } else {
        s_q[(s_qh + s_qn) % NODES] = (uint16_t)i;
    }
    s_qn++;
    s_n[i].flags |= N_QUEUED;
}

static bool needs_def(const node_t *n, uint32_t seq) { return !n->def_seq || seq - n->def_seq > LOOKBACK; }

// ---- adverts (BLE host task) -------------------------------------------------------

void track_seen(const uint8_t addr[6], uint8_t addr_type, uint8_t props, int8_t rssi, const uint8_t *data, uint8_t len)
{
    if (!s_mu || addr_type > 3 || rssi == 127) return;  // (no address: anonymous; 127: no RSSI)
    static const uint8_t ones[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    if (!memcmp(addr, ones, 6)) return;  // (never written: an all-ones address is reserved)
    int v = -rssi;
    uint8_t peak = (uint8_t)(v < 1 ? 1 : v > 126 ? 126 : v);
    bool random = addr_type & 1;
    uint32_t now = (uint32_t)now_ms();
    xSemaphoreTake(s_mu, portMAX_DELAY);
    if (!s_running) {
        xSemaphoreGive(s_mu);
        return;
    }
    int i = node_find(addr, random);
    if (i < 0) {
        i = node_new(addr, random, now);
        if (i < 0) {
            s_dropped++;
            xSemaphoreGive(s_mu);
            return;
        }
        node_t *n = &s_n[i];
        // props (from the report): connectable 1, scannable 2, directed 4, scan response 8, legacy 16
        n->props = (uint8_t)((props & 1) << 3 | (props & 2) << 1 | (props & 4) >> 1 | (props & 16) >> 4);
        for (int k = 0; k + 1 < len;) {  // the first manufacturer data's company id, and a name
            uint8_t l = data[k], t = data[k + 1];
            if (!l || k + 1 + l > len) break;
            if (t == 0xFF && l >= 3 && n->company == 0xFFFF) n->company = (uint16_t)(data[k + 2] | data[k + 3] << 8);
#if TRK_NAMES
            if ((t == 0x09 || t == 0x08) && !n->name_len) {
                int m = l - 1 > TRK_NAME_MAX ? TRK_NAME_MAX : l - 1;
                memcpy(n->name, data + k + 2, m);
                n->name_len = (uint8_t)m;
            }
#endif
            k += 1 + l;
        }
    }
    node_t *n = &s_n[i];
    n->heard = now;
    if (!n->peak || peak < n->peak) n->peak = peak;
    if (n->cnt < 255) n->cnt++;
    if (!(n->flags & (N_SET | N_QUEUED))) q_push(i, false);
    xSemaphoreGive(s_mu);
}

void track_scan_state(bool on)
{
    if (!s_mu) return;
    int64_t t = esp_timer_get_time();
    xSemaphoreTake(s_mu, portMAX_DELAY);
    if (s_scan_on) s_scan_acc += t - s_scan_since;
    s_scan_on = on;
    s_scan_since = t;
    xSemaphoreGive(s_mu);
}

// ---- frames (the task; s_mu held while building) -----------------------------------

static int64_t net_off(void)
{
    int64_t a, b;
    do a = mesh_net_off(), b = mesh_net_off();
    while (a != b);  // (written by the game loop)
    return a;
}

// The share of the time since the last scan fraction that the scan was listening, 0-100 %.
static uint8_t scan_frac(int64_t end_us)
{
    int64_t acc = s_scan_acc + (s_scan_on ? end_us - s_scan_since : 0), span = end_us - s_frac_from;
    if (span <= 0) return 0;
    int64_t pct = acc * TRK_SCAN_WIN_MS * 100 / ((int64_t)TRK_SCAN_ITVL_MS * span);
    return (uint8_t)(pct < 0 ? 0 : pct > 100 ? 100 : pct);
}

// Builds the frame closing at `now` into s_frm, starting at bit `start` (the open sector's bit position mod 8),
// for sector `seq`, without changing anything. Returns the bit count (from 0, including `start`); *used: queue
// items it takes (entries, and stale ones passed over).
static uint32_t build(uint32_t seq, uint32_t now, int frac, uint32_t start, uint16_t *used)
{
    memset(s_frm, 0xFF, sizeof s_frm);
    bw_t w = {s_frm, start, sizeof s_frm * 8};
    for (int k = 0; k < s_set_n; k++) {
        const node_t *n = &s_n[s_set[k]];
        put(&w, n->cnt || now - n->heard >= DROP_MS ? 0 : 1, 1);
    }
    uint16_t ent[ENTRIES_MAX];
    int ne = 0;
    uint16_t u = 0;
    for (; u < s_qn && ne < ENTRIES_MAX; u++) {
        uint16_t i = s_q[(s_qh + u) % NODES];
        const node_t *n = &s_n[i];
        if (n->idx == NONE) continue;
        if (n->flags & N_SET ? needs_def(n, seq) : n->cnt > 0) ent[ne++] = i;
    }
    *used = u;
    put(&w, ne ? 0 : 1, 1);
    if (ne) {
        put(&w, ne - 1, 4);
        for (int e = 0; e < ne; e++) {
            const node_t *n = &s_n[ent[e]];
            bool def = needs_def(n, seq);
            put(&w, n->idx, 16);
            put(&w, def, 1);
            if (def) put_def(&w, n);
            if (!(n->flags & N_SET)) put(&w, sighting(n), 8);
        }
    }
    for (int k = 0; k < s_set_n; k++) {
        const node_t *n = &s_n[s_set[k]];
        if (n->cnt) put(&w, sighting(n), 8);
        else if (now - n->heard >= DROP_MS) put(&w, 0, 8);  // leaves the set
    }
    if (frac >= 0) {
        put(&w, (uint32_t)frac, 7);
        pad(&w);
    }
    return w.pos;
}

// The frame just built is in: the set, the queue and the counts move on.
static void commit(uint32_t seq, uint32_t now, uint16_t used)
{
    uint16_t m = 0;
    for (int k = 0; k < s_set_n; k++) {
        node_t *n = &s_n[s_set[k]];
        if (!n->cnt && now - n->heard >= DROP_MS) {
            n->flags &= ~N_SET;
            continue;
        }
        n->peak = n->cnt = 0;
        s_set[m++] = s_set[k];
    }
    int taken = 0;
    for (uint16_t u = 0; u < used; u++) {
        uint16_t i = s_q[(s_qh + u) % NODES];
        node_t *n = &s_n[i];
        n->flags &= ~N_QUEUED;
        if (n->idx == NONE || taken >= ENTRIES_MAX) continue;
        if (n->flags & N_SET) {
            if (needs_def(n, seq)) n->def_seq = seq, taken++;
        } else if (n->cnt) {
            if (needs_def(n, seq)) n->def_seq = seq;
            n->peak = n->cnt = 0;
            n->flags |= N_SET;
            s_set[m++] = i;
            taken++;
        }
    }
    s_set_n = m;
    s_qh = (uint16_t)((s_qh + used) % NODES);
    s_qn = (uint16_t)(s_qn - used);
}

static void renumber(void)
{
    uint32_t idx = IDX_FIRST;
    for (int i = 0; i < NODES; i++)
        if (s_n[i].flags & N_USED) {
            s_n[i].idx = (uint16_t)idx++;
            s_n[i].def_seq = 0;
        }
    s_next_idx = idx;
    s_renumber = false;
    s_pend2 |= FL2_RENUMBERED;
    ESP_LOGI(TAG, "indices renumbered (%lu nodes)", (unsigned long)(idx - IDX_FIRST));
}

static void prune(uint32_t now)
{
    for (int i = 0; i < NODES; i++) {
        node_t *n = &s_n[i];
        if (!(n->flags & N_USED) || (n->flags & (N_SET | N_QUEUED))) continue;
        if (now - n->heard > (n->flags & N_ROT ? PRUNE_ROT_MS : PRUNE_FIXED_MS)) node_free(i);
    }
}

// ---- flash (the task) --------------------------------------------------------------

static bool hdr_seq(uint32_t slot, uint32_t *seq)
{
    uint32_t q;
    if (esp_partition_read(s_part, (size_t)slot * SECTOR, &q, 4) != ESP_OK) return false;
    if (q == 0 || q == 0xFFFFFFFFu || slot_of(q) != slot) return false;
    *seq = q;
    return true;
}

// The open sector's whole bytes to flash (and its last part byte, padded with ones, if pad).
static void flush(bool pad_byte)
{
    if (!s_open) return;
    uint32_t end = pad_byte ? (s_bitpos + 7) >> 3 : s_bitpos >> 3;
    if (pad_byte) s_bitpos = end * 8;
    if (end > s_flushed &&
        esp_partition_write(s_part, (size_t)slot_of(s_newest) * SECTOR + s_flushed, s_sec + s_flushed, end - s_flushed) !=
            ESP_OK)
        ESP_LOGW(TAG, "write failed (sector %lu at %lu)", (unsigned long)s_newest, (unsigned long)s_flushed);
    s_flushed = end;
}

static bool erase_next(void)
{
    uint32_t seq = s_newest + 1;
    if (esp_partition_erase_range(s_part, (size_t)slot_of(seq) * SECTOR, SECTOR) != ESP_OK) {
        ESP_LOGE(TAG, "erase failed: logging stops");
        return false;
    }
    return true;
}

// The header of sector s_newest + 1, into s_sec (under s_mu, the sector erased already). Its first frame starts
// at frame_start.
static void sector_begin(uint32_t frame_start)
{
    uint32_t seq = ++s_newest;
    if (!s_oldest) s_oldest = seq;
    if (seq >= s_oldest + s_nsec) s_oldest = seq - s_nsec + 1;
    s_open = true;
    memset(s_sec, 0xFF, sizeof s_sec);
    s_flushed = 0;
    int64_t off = net_off();
    s_sec_off = off;
    uint16_t frac_off = (uint16_t)((1u << FRAC_P) - s_since_frac);
    uint8_t *h = s_sec;
    memcpy(h + 0, &seq, 4);
    memcpy(h + 4, &frac_off, 2);
    memcpy(h + 6, &frame_start, 4);
    memcpy(h + 10, &off, 8);
    h[18] = (uint8_t)(int8_t)RATE;
    h[19] = (uint8_t)(FRAC_P | s_pend | (TRK_COMPANY ? FL_COMPANY : 0) | (TRK_NAMES ? FL_NAMES : 0));
    h[20] = s_pend2;
    h[21] = LOOKBACK;
    memcpy(h + 22, &s_set_n, 2);
    uint32_t p = HDR_FIXED;
    int stale = 0;
    for (int k = 0; k < s_set_n; k++) {
        const node_t *n = &s_n[s_set[k]];
        memcpy(h + p, &n->idx, 2);
        p += 2;
        if (needs_def(n, seq)) stale++;
    }
    // In the set with their definitions now out of the window: more than a frame's entries, listed here.
    uint16_t relist = (uint16_t)(stale > ENTRIES_MAX ? stale : 0);
    memcpy(h + p, &relist, 2);
    p += 2;
    bw_t w = {s_sec, p * 8, SECTOR * 8};
    for (int k = 0; k < s_set_n; k++) {
        node_t *n = &s_n[s_set[k]];
        if (!needs_def(n, seq)) continue;
        if (relist) {
            put(&w, n->idx, 16);
            put_def(&w, n);
            n->def_seq = seq;
        } else if (!(n->flags & N_QUEUED)) {
            q_push(s_set[k], true);  // a refresh, in the first frame
        }
    }
    pad(&w);
    s_bitpos = w.pos;
    s_pend = s_pend2 = 0;
    ESP_LOGI(TAG, "sector %lu: %u in the set, %u re-listed, header %lu bytes", (unsigned long)seq, s_set_n, relist,
             (unsigned long)(s_bitpos >> 3));
}

// Closes the frame that ends at `end` (local ms).
static void frame_close(int64_t end)
{
    uint32_t now = (uint32_t)end;
    int64_t end_us = end * 1000;
    xSemaphoreTake(s_mu, portMAX_DELAY);
    if (s_renumber) renumber();
    if (s_open && llabs(net_off() - s_sec_off) > NET_JUMP_MS) s_pend |= FL_NETJUMP;
    int frac = s_since_frac + 1 >= (1u << FRAC_P) ? scan_frac(end_us) : -1;
    uint16_t used = 0;
    uint32_t bits = 0;
    bool fits = false;
    if (s_open && !s_pend && !s_pend2) {
        bits = build(s_newest, now, frac, s_bitpos & 7, &used);
        fits = (s_bitpos & ~7u) + bits <= SECTOR * 8 && bits <= sizeof s_frm * 8;
    }
    if (!fits) {
        // A new sector: the old one's last byte out, the next erased (not holding the adverts up), its header.
        xSemaphoreGive(s_mu);
        flush(true);
        if (!erase_next()) {
            s_running = false;
            return;
        }
        xSemaphoreTake(s_mu, portMAX_DELAY);
        sector_begin((uint32_t)(end - FRAME_MS));
        bits = build(s_newest, now, frac, s_bitpos & 7, &used);
        if ((s_bitpos & ~7u) + bits > SECTOR * 8 || bits > sizeof s_frm * 8) {
            ESP_LOGE(TAG, "a frame of %lu bits doesn't fit a sector: logging stops", (unsigned long)bits);
            s_running = false;
            xSemaphoreGive(s_mu);
            return;
        }
    }
    uint32_t base = s_bitpos >> 3;
    for (uint32_t k = 0; k < (bits + 7) >> 3; k++) s_sec[base + k] &= s_frm[k];
    s_bitpos = base * 8 + bits;
    commit(s_newest, now, used);
    if (frac >= 0) {
        s_since_frac = 0;
        s_scan_acc = 0;
        s_scan_since = s_frac_from = end_us;
    } else {
        s_since_frac++;
    }
    prune(now);
    xSemaphoreGive(s_mu);
    flush(false);
}

static void run_start(void)
{
    int64_t t = now_ms();
    xSemaphoreTake(s_mu, portMAX_DELAY);
    for (int i = 0; i < NODES; i++) {
        s_n[i].flags &= ~(N_SET | N_QUEUED);
        s_n[i].peak = s_n[i].cnt = 0;
        s_n[i].def_seq = 0;  // definitions don't reach back past a run's start
    }
    s_set_n = s_qn = 0;
    s_since_frac = 0;
    s_scan_acc = 0;
    s_scan_since = s_frac_from = t * 1000;
    s_pend |= FL_RUN;
    s_running = true;
    xSemaphoreGive(s_mu);
    s_next_end = t + FRAME_MS;
    ESP_LOGI(TAG, "logging on");
}

static void run_stop(void)
{
    xSemaphoreTake(s_mu, portMAX_DELAY);
    s_running = false;
    xSemaphoreGive(s_mu);
    flush(true);
    s_open = false;  // the next run starts a fresh sector
    ESP_LOGI(TAG, "logging off (%lu adverts dropped: node table full)", (unsigned long)s_dropped);
}

// ---- readout -----------------------------------------------------------------------

void track_request(uint16_t conn, const uint8_t *p, uint16_t n)
{
    if (!s_mu || !n) return;
    uint32_t from = 0;
    if (n >= 5) from = p[1] | p[2] << 8 | p[3] << 16 | (uint32_t)p[4] << 24;
    xSemaphoreTake(s_mu, portMAX_DELAY);
    if (p[0] == 0) {
        if (conn == s_rd_conn) s_rd_conn = NONE;
    } else if (p[0] <= 2) {
        s_rd_conn = conn;
        s_rd_op = p[0];
        s_rd_from = from;
        s_rd_start = true;
    }
    xSemaphoreGive(s_mu);
    if (s_task) xTaskNotifyGive(s_task);
}

void track_conn_down(uint16_t conn)
{
    if (!s_mu) return;
    xSemaphoreTake(s_mu, portMAX_DELAY);
    if (conn == s_rd_conn) s_rd_conn = NONE;
    xSemaphoreGive(s_mu);
}

// Sends what it can; true if more is waiting (a full send queue).
static bool pump(void)
{
    xSemaphoreTake(s_mu, portMAX_DELAY);
    uint16_t conn = s_rd_conn;
    if (conn != NONE && s_rd_start) {
        s_rd_start = false;
        s_rd_ended = false;
        uint32_t from = s_rd_from;
        if (!from && s_rd_op == 2) from = s_newest > LOOKBACK ? s_newest - LOOKBACK : 1;
        s_rd_seq = from > s_oldest ? from : s_oldest;
        if (!s_rd_seq) s_rd_seq = 1;
        s_rd_off = 0;
    }
    xSemaphoreGive(s_mu);
    if (conn == NONE || !s_part) return false;
    size_t mtu = ble_track_chunk(conn);
    uint32_t chunk = mtu > 6 + 20 ? (uint32_t)(mtu - 6) : 20;
    if (chunk > 240) chunk = 240;
    static uint8_t buf[6 + 240];
    for (int sent = 0; sent < 16; sent++) {
        if (s_oldest && s_rd_seq < s_oldest) s_rd_seq = s_oldest, s_rd_off = 0;
        uint32_t limit = !s_newest || s_rd_seq > s_newest ? 0 : (s_rd_seq == s_newest && s_open) ? s_flushed : SECTOR;
        if (s_rd_off >= limit) {  // caught up
            if (!s_rd_ended) {
                memset(buf, 0xFF, 4);
                if (ble_track_notify(conn, buf, 4)) return true;
                s_rd_ended = true;
                ESP_LOGI(TAG, "readout caught up (sector %lu)", (unsigned long)s_rd_seq);
                if (s_rd_op == 1) {
                    xSemaphoreTake(s_mu, portMAX_DELAY);
                    if (s_rd_conn == conn && !s_rd_start) s_rd_conn = NONE;
                    xSemaphoreGive(s_mu);
                }
            }
            return false;
        }
        uint32_t seq;
        if (s_rd_off == 0 && (!hdr_seq(slot_of(s_rd_seq), &seq) || seq != s_rd_seq)) {  // not there: the next
            s_rd_seq++;
            continue;
        }
        uint32_t n = limit - s_rd_off < chunk ? limit - s_rd_off : chunk;
        memcpy(buf, &s_rd_seq, 4);
        uint16_t off16 = (uint16_t)s_rd_off;
        memcpy(buf + 4, &off16, 2);
        if (esp_partition_read(s_part, (size_t)slot_of(s_rd_seq) * SECTOR + s_rd_off, buf + 6, n) != ESP_OK) {
            s_rd_seq++, s_rd_off = 0;
            continue;
        }
        if (ble_track_notify(conn, buf, 6 + n)) return true;  // (full: again shortly)
        s_rd_off += n;
        if (s_rd_off >= SECTOR) s_rd_seq++, s_rd_off = 0;
    }
    return true;
}

// ---- the task ----------------------------------------------------------------------

static void task(void *arg)
{
    bool busy = false;
    for (;;) {
        int64_t t = now_ms();
        uint32_t wait = busy ? 10 : 1000;
        if (s_running && s_next_end - t < wait) wait = s_next_end > t ? (uint32_t)(s_next_end - t) : 0;
        if (wait) ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(wait) ? pdMS_TO_TICKS(wait) : 1);
        bool want = s_want;
        if (want && !s_running) run_start();
        else if (!want && s_running) run_stop();
        t = now_ms();
        while (s_running && t >= s_next_end) {
            frame_close(s_next_end);
            s_next_end += FRAME_MS;
        }
        busy = pump();
    }
}

void track_set_on(bool on)
{
    if (on == s_want) return;
    s_want = on;
    if (s_task) xTaskNotifyGive(s_task);
}

void track_init(void)
{
    s_part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, (esp_partition_subtype_t)0x42, "trackers");
    if (!s_part) {
        ESP_LOGW(TAG, "no trackers partition (old partition table?): not logging");
        return;
    }
    s_nsec = s_part->size / SECTOR;
    for (uint32_t i = 0; i < s_nsec; i++) {
        uint32_t q;
        if (hdr_seq(i, &q) && q > s_newest) s_newest = q;
    }
    s_oldest = s_newest;
    while (s_oldest > 1 && s_newest - (s_oldest - 1) < s_nsec) {
        uint32_t q;
        if (!hdr_seq(slot_of(s_oldest - 1), &q) || q != s_oldest - 1) break;
        s_oldest--;
    }
    memset(s_hash, 0xFF, sizeof s_hash);
    s_mu = xSemaphoreCreateMutex();
    xTaskCreate(task, "track", 4096, NULL, 4, &s_task);
    ESP_LOGI(TAG, "%lu sectors, sequences %lu..%lu", (unsigned long)s_nsec, (unsigned long)s_oldest,
             (unsigned long)s_newest);
}

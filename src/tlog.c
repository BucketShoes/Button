#include "tlog.h"
#include <string.h>
#include "esp_log.h"
#include "esp_partition.h"
#include "mesh.h"

static const char *TAG = "tlog";

// Sector: header (u32 magic, u32 sequence, i64 network ms when opened), then records (u8 len, len
// bytes) up to the first 0xFF length (erased flash). The sector with the highest sequence is the one
// being written; sequence s is always in sector (s - 1) % n, so an address (sequence * SECTOR +
// offset) finds its sector, and the oldest is erased and reused when the newest fills.
#define SECTOR 4096
#define MAGIC 0x31474C54u  // "TLG1"
#define SECT_HDR 16
#define ERASED 0xFF
#define REC_HDR 6          // u16 origin, u24 time, u8 type
#define SNAP_T 5           // a snapshot's high 40 bits of time
#define REC_MAX (REC_HDR + SNAP_T + TLOG_PL_MAX)
#define LOW 0xFFFFFFLL     // the low 24 bits
#define SNAPS 8            // snapshots remembered per origin (to start a catch-up from)

typedef struct {
    uint16_t id;  // 0: empty slot
    int64_t newest;
    uint8_t n_snap, next_snap;  // snapshots in snap[] (a ring), and where the next one goes
    struct {
        uint32_t addr;
        int64_t t;
    } snap[SNAPS];
} origin_t;

static const esp_partition_t *s_part;
static int s_n;          // sectors in the partition
static uint32_t s_seq;   // the sequence of the sector being written (0: none)
static uint32_t s_off;   // next free byte in it
static uint32_t s_first; // the oldest sequence still in the ring
static origin_t s_o[TLOG_ORIGINS];

static int sector_of(uint32_t seq) { return (int)((seq - 1) % (uint32_t)s_n); }
uint32_t tlog_tail(void) { return s_part ? s_seq * SECTOR + s_off : 0; }
uint32_t tlog_oldest(void) { return s_part ? s_first * SECTOR + SECT_HDR : 0; }

static bool sector_hdr(int i, uint32_t *seq)
{
    uint32_t h[2];
    if (esp_partition_read(s_part, (size_t)i * SECTOR, h, sizeof h) != ESP_OK) return false;
    if (h[0] != MAGIC || h[1] == 0 || h[1] == 0xFFFFFFFFu) return false;
    *seq = h[1];
    return true;
}

static bool sector_open(uint32_t seq)
{
    int i = sector_of(seq);
    if (esp_partition_erase_range(s_part, (size_t)i * SECTOR, SECTOR) != ESP_OK) return false;
    uint8_t h[SECT_HDR];
    uint32_t m = MAGIC;
    int64_t t = mesh_net_ms64();
    memcpy(h, &m, 4);
    memcpy(h + 4, &seq, 4);
    memcpy(h + 8, &t, 8);
    if (esp_partition_write(s_part, (size_t)i * SECTOR, h, sizeof h) != ESP_OK) return false;
    s_seq = seq;
    s_off = SECT_HDR;
    if (seq >= s_first + (uint32_t)s_n) s_first = seq - (uint32_t)s_n + 1;  // (it reused the oldest sector)
    return true;
}

// ---- origins ----------------------------------------------------------------------

int tlog_slot(uint16_t origin)
{
    if (!origin) return -1;
    for (int i = 0; i < TLOG_ORIGINS; i++)
        if (s_o[i].id == origin) return i;
    return -1;
}

static int slot_add(uint16_t origin)
{
    int i = tlog_slot(origin);
    if (i >= 0) return i;
    int pick = -1;
    for (i = 0; i < TLOG_ORIGINS && pick < 0; i++)
        if (!s_o[i].id) pick = i;
    if (pick < 0) {  // full: forget the one quiet the longest
        pick = 0;
        for (i = 1; i < TLOG_ORIGINS; i++)
            if (s_o[i].newest < s_o[pick].newest) pick = i;
        ESP_LOGW(TAG, "forgetting origin %04X", s_o[pick].id);
    }
    memset(&s_o[pick], 0, sizeof s_o[pick]);
    s_o[pick].id = origin;
    return pick;
}

bool tlog_origin(int slot, uint16_t *id, int64_t *newest)
{
    if (slot < 0 || slot >= TLOG_ORIGINS || !s_o[slot].id) return false;
    *id = s_o[slot].id;
    *newest = s_o[slot].newest;
    return true;
}

int64_t tlog_newest(uint16_t origin)
{
    int i = tlog_slot(origin);
    return i < 0 ? 0 : s_o[i].newest;
}

static void note(int slot, int64_t t, bool snap, uint32_t addr)
{
    origin_t *o = &s_o[slot];
    if (t > o->newest) o->newest = t;
    if (snap) {
        o->snap[o->next_snap].addr = addr;
        o->snap[o->next_snap].t = t;
        o->next_snap = (uint8_t)((o->next_snap + 1) % SNAPS);
        if (o->n_snap < SNAPS) o->n_snap++;
    }
}

uint32_t tlog_latest_snap(int slot, int64_t *t)
{
    *t = 0;
    if (slot < 0 || slot >= TLOG_ORIGINS || !s_o[slot].id) return 0;
    const origin_t *o = &s_o[slot];
    uint32_t oldest = tlog_oldest(), best = 0;
    for (int k = 0; k < o->n_snap; k++)
        if (o->snap[k].addr >= oldest && o->snap[k].t > *t) best = o->snap[k].addr, *t = o->snap[k].t;
    return best;
}

uint32_t tlog_start(int slot, int64_t after, bool latest)
{
    if (slot < 0 || slot >= TLOG_ORIGINS || !s_o[slot].id) return 0;
    const origin_t *o = &s_o[slot];
    int n = o->n_snap;
    uint32_t oldest = tlog_oldest(), best = 0, first = 0;
    int64_t best_t = -1, first_t = 0;
    for (int k = 0; k < n; k++) {
        uint32_t a = o->snap[k].addr;
        int64_t t = o->snap[k].t;
        if (a < oldest) continue;  // erased since
        if (!first || t < first_t) first = a, first_t = t;
        bool fits = after ? t <= after : latest;
        if (fits && t > best_t) best = a, best_t = t;
    }
    return best ? best : first;
}

uint32_t tlog_from(int64_t t)
{
    uint32_t oldest = tlog_oldest(), start = UINT32_MAX;
    if (t <= 0) return oldest;
    for (int i = 0; i < TLOG_ORIGINS; i++) {
        const origin_t *o = &s_o[i];
        if (!o->id || o->newest <= t) continue;  // (nothing of it after t)
        uint32_t best = 0;
        int64_t best_t = -1;
        for (int k = 0; k < o->n_snap; k++)
            if (o->snap[k].addr >= oldest && o->snap[k].t <= t && o->snap[k].t > best_t)
                best = o->snap[k].addr, best_t = o->snap[k].t;
        if (!best) return oldest;  // (its snapshot at or before t isn't among those remembered: from the start)
        if (best < start) start = best;
    }
    return start == UINT32_MAX ? tlog_tail() : start;
}

// ---- reading ----------------------------------------------------------------------

static int64_t place(int64_t ctx, uint32_t low)
{
    int64_t t = (ctx & ~LOW) | low;
    if (t < ctx) t += LOW + 1;
    return t;
}

void tlog_cur_init(tlog_cur_t *c, uint32_t addr)
{
    memset(c, 0, sizeof *c);
    c->addr = addr;
}

static int64_t *cur_ctx(tlog_cur_t *c, uint16_t origin)
{
    int i = tlog_slot(origin);
    if (i < 0) return NULL;
    if (c->id[i] != origin) {  // a slot reused since: start that origin again
        c->id[i] = origin;
        c->ctx[i] = 0;
    }
    return &c->ctx[i];
}

// The raw record at the cursor (false at the tail); advances past it.
static uint32_t s_ok_seq;  // the last sector whose header was checked and matched its place
static bool read_raw(uint32_t *addr, uint8_t *b, uint8_t *len)
{
    uint32_t tail = tlog_tail();
    for (;;) {
        if (*addr < tlog_oldest()) *addr = tlog_oldest();
        if (*addr >= tail) return false;
        uint32_t seq = *addr / SECTOR, off = *addr % SECTOR;
        if (off < SECT_HDR) off = SECT_HDR;
        if (seq != s_ok_seq) {
            uint32_t h;
            if (!sector_hdr(sector_of(seq), &h) || h != seq) {  // missing or damaged: on to the next
                *addr = (seq + 1) * SECTOR + SECT_HDR;
                continue;
            }
            s_ok_seq = seq;
        }
        size_t want = SECTOR - off < 1 + REC_MAX ? SECTOR - off : 1 + REC_MAX;
        uint8_t buf[1 + REC_MAX];
        if (want < 1 || esp_partition_read(s_part, (size_t)sector_of(seq) * SECTOR + off, buf, want) != ESP_OK) {
            *addr = (seq + 1) * SECTOR + SECT_HDR;
            continue;
        }
        uint8_t n = buf[0];
        if (n == ERASED || n < REC_HDR || n > REC_MAX || 1 + n > want) {  // end of this sector (or damage)
            *addr = (seq + 1) * SECTOR + SECT_HDR;
            continue;
        }
        memcpy(b, buf + 1, n);
        *len = n;
        *addr = seq * SECTOR + off + 1 + n;
        return true;
    }
}

static void decode(const uint8_t *b, uint8_t n, int64_t *ctx, tlog_rec_t *r)
{
    r->origin = (uint16_t)(b[0] | b[1] << 8);
    uint32_t low = b[2] | b[3] << 8 | (uint32_t)b[4] << 16;
    r->type = b[5];
    const uint8_t *p = b + REC_HDR;
    int pn = n - REC_HDR;
    r->t = 0;
    if (r->type == TLOG_SNAP && pn >= SNAP_T) {
        int64_t hi = 0;
        for (int k = SNAP_T - 1; k >= 0; k--) hi = hi << 8 | p[k];
        r->t = hi << 24 | low;
        p += SNAP_T, pn -= SNAP_T;
    } else if (ctx && *ctx) {
        r->t = place(*ctx, low);
    }
    if (ctx && r->t) *ctx = r->t;
    if (pn > TLOG_PL_MAX) pn = TLOG_PL_MAX;
    r->n = (uint8_t)(pn < 0 ? 0 : pn);
    memcpy(r->pl, p, r->n);
}

bool tlog_read(tlog_cur_t *c, tlog_rec_t *r)
{
    if (!s_part) return false;
    uint8_t b[REC_MAX], n;
    if (!read_raw(&c->addr, b, &n)) return false;
    uint16_t origin = (uint16_t)(b[0] | b[1] << 8);
    decode(b, n, cur_ctx(c, origin), r);
    return true;
}

// ---- writing ----------------------------------------------------------------------

bool tlog_add(uint16_t origin, int64_t t, uint8_t type, const uint8_t *pl, uint8_t n)
{
    if (!s_part || !origin || t <= 0 || n > TLOG_PL_MAX) return false;
    int i = tlog_slot(origin);
    int64_t newest = i < 0 ? 0 : s_o[i].newest;
    if (t <= newest) return false;  // have it (or newer)
    if (type != TLOG_SNAP && (!newest || t - newest > LOW / 2)) {
        ESP_LOGW(TAG, "%04X type %u at %lld: can't be placed (newest %lld)", origin, type, (long long)t, (long long)newest);
        return false;
    }
    uint8_t b[1 + REC_MAX];
    uint8_t len = REC_HDR;
    b[1] = (uint8_t)origin, b[2] = (uint8_t)(origin >> 8);
    b[3] = (uint8_t)t, b[4] = (uint8_t)(t >> 8), b[5] = (uint8_t)(t >> 16);
    b[6] = type;
    if (type == TLOG_SNAP) {
        int64_t hi = t >> 24;
        for (int k = 0; k < SNAP_T; k++) b[1 + len++] = (uint8_t)(hi >> (8 * k));
    }
    memcpy(b + 1 + len, pl, n);
    len += n;
    b[0] = len;
    if (s_off + 1 + len > SECTOR && !sector_open(s_seq + 1)) {
        ESP_LOGE(TAG, "can't open the next sector");
        return false;
    }
    uint32_t addr = tlog_tail();
    // Length and body in one write; a power loss part way is caught by the length checks (mostly).
    if (esp_partition_write(s_part, (size_t)sector_of(s_seq) * SECTOR + s_off, b, 1 + len) != ESP_OK) return false;
    s_off += 1 + len;
    if (i < 0) i = slot_add(origin);
    note(i, t, type == TLOG_SNAP, addr);
    return true;
}

// ---- start ------------------------------------------------------------------------

int64_t tlog_init(void)
{
    s_part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, (esp_partition_subtype_t)0x41, "timeline");
    if (!s_part) {
        ESP_LOGW(TAG, "no timeline partition (old partition table?): not logging");
        return 0;
    }
    s_n = (int)(s_part->size / SECTOR);
    // The newest sector, and the run of sectors before it that are still in sequence.
    uint32_t newest = 0;
    bool resized = false;
    for (int i = 0; i < s_n; i++) {
        uint32_t seq;
        if (!sector_hdr(i, &seq)) continue;
        if (sector_of(seq) != i) resized = true;
        else if (seq > newest) newest = seq;
    }
    if (resized) {
        // A sector where this ring wouldn't put it: written by a ring of another size (128 KB until 2026-12-25), so
        // sectors in place and out of place are from different times. All of it goes, or old sectors would turn up
        // in the middle of the new ring's.
        ESP_LOGW(TAG, "the ring's size changed: erased");
        if (esp_partition_erase_range(s_part, 0, (size_t)s_n * SECTOR) != ESP_OK) goto fail;
        newest = 0;
    }
    if (!newest) {
        s_first = 1;
        if (!sector_open(1)) goto fail;
        ESP_LOGI(TAG, "%d sectors, empty: started", s_n);
        return 0;
    }
    s_first = newest;
    while (s_first > 1 && newest - (s_first - 1) < (uint32_t)s_n) {
        uint32_t seq;
        if (!sector_hdr(sector_of(s_first - 1), &seq) || seq != s_first - 1) break;
        s_first--;
    }
    s_seq = newest;
    s_off = SECTOR;  // (no tail yet: read_raw reads everything up to here)
    // Every record, oldest first: each origin's newest and its snapshots, and where writing carries on.
    static tlog_cur_t c;  // (static: too big for the stack)
    tlog_cur_init(&c, tlog_oldest());
    uint32_t count = 0, placed = 0;
    int64_t latest = 0;
    uint8_t b[REC_MAX], n;
    uint32_t end = tlog_oldest();
    for (;;) {
        if (!read_raw(&c.addr, b, &n)) break;
        if (c.addr / SECTOR == s_seq) end = c.addr;  // (in the newest sector: the tail so far)
        uint16_t origin = (uint16_t)(b[0] | b[1] << 8);
        if (!origin) continue;
        int i = slot_add(origin);
        tlog_rec_t r;
        decode(b, n, cur_ctx(&c, origin), &r);
        count++;
        if (!r.t) continue;
        placed++;
        // The address a record started at: from the end and its length (a new sector starts at its header).
        uint32_t start = c.addr - 1 - n;
        note(i, r.t, r.type == TLOG_SNAP, start);
        if (r.t > latest) latest = r.t;
    }
    s_off = end / SECTOR == s_seq ? end % SECTOR : SECT_HDR;
    // Writing goes on only over erased flash: after a damaged record, a fresh sector next time.
    uint8_t next = 0;
    if (s_off < SECTOR &&
        (esp_partition_read(s_part, (size_t)sector_of(s_seq) * SECTOR + s_off, &next, 1) != ESP_OK || next != ERASED))
        s_off = SECTOR;
    ESP_LOGI(TAG, "%d sectors, %lu in use (seq %lu..%lu), %lu records (%lu placed), writing at %lu", s_n,
             (unsigned long)(s_seq - s_first + 1), (unsigned long)s_first, (unsigned long)s_seq, (unsigned long)count,
             (unsigned long)placed, (unsigned long)s_off);
    return latest;
fail:
    ESP_LOGE(TAG, "flash error: not logging");
    s_part = NULL;
    return 0;
}

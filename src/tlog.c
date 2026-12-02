#include "tlog.h"
#include <string.h>
#include "esp_log.h"
#include "esp_partition.h"
#include "mesh.h"

static const char *TAG = "tlog";

// Sector: header (u32 magic, u32 sequence, i64 network ms when opened), then records (u8 len, len
// bytes) up to the first 0xFF length (erased flash). The sector with the highest sequence is the one
// being written; the oldest is erased and reused when it fills.
#define SECTOR 4096
#define MAGIC 0x31474C54u  // "TLG1"
#define SECT_HDR 16
#define ERASED 0xFF

static const esp_partition_t *s_part;
static int s_n;           // sectors in the partition
static int s_cur;         // sector being written
static uint32_t s_seq;    // its sequence number
static uint32_t s_off;    // next free byte in it

static bool sector_hdr(int i, uint32_t *seq)
{
    uint32_t h[2];
    if (esp_partition_read(s_part, (size_t)i * SECTOR, h, sizeof h) != ESP_OK) return false;
    if (h[0] != MAGIC || h[1] == 0xFFFFFFFFu) return false;
    *seq = h[1];
    return true;
}

static bool sector_open(int i, uint32_t seq)
{
    if (esp_partition_erase_range(s_part, (size_t)i * SECTOR, SECTOR) != ESP_OK) return false;
    uint8_t h[SECT_HDR];
    uint32_t m = MAGIC;
    int64_t t = mesh_net_ms64();
    memcpy(h, &m, 4);
    memcpy(h + 4, &seq, 4);
    memcpy(h + 8, &t, 8);
    if (esp_partition_write(s_part, (size_t)i * SECTOR, h, sizeof h) != ESP_OK) return false;
    s_cur = i;
    s_seq = seq;
    s_off = SECT_HDR;
    return true;
}

// Where writing carries on in the current sector: past the last whole record.
static bool find_end(int *count)
{
    uint8_t buf[256];
    uint32_t off = SECT_HDR, base = 0, have = 0;
    *count = 0;
    for (;;) {
        if (off + 1 > SECTOR) break;
        if (off + 1 + TLOG_REC_MAX > base + have) {  // refill so a whole record header and body are in buf
            base = off;
            have = SECTOR - off < sizeof buf ? SECTOR - off : sizeof buf;
            if (esp_partition_read(s_part, (size_t)s_cur * SECTOR + base, buf, have) != ESP_OK) return false;
        }
        uint8_t len = buf[off - base];
        if (len == ERASED) break;
        if (len == 0 || len > TLOG_REC_MAX || off + 1 + len > SECTOR) {
            // A torn or damaged record: nothing after it in this sector can be trusted to line up.
            ESP_LOGW(TAG, "sector %d: bad record length %u at %lu, the rest of it is skipped", s_cur, len,
                     (unsigned long)off);
            off = SECTOR;
            break;
        }
        off += 1 + len;
        (*count)++;
    }
    s_off = off;
    return true;
}

bool tlog_init(void)
{
    s_part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, (esp_partition_subtype_t)0x41, "timeline");
    if (!s_part) {
        ESP_LOGW(TAG, "no timeline partition (old partition table?): not logging");
        return false;
    }
    s_n = (int)(s_part->size / SECTOR);
    int newest = -1, used = 0;
    uint32_t best = 0;
    for (int i = 0; i < s_n; i++) {
        uint32_t seq;
        if (!sector_hdr(i, &seq)) continue;
        used++;
        if (newest < 0 || seq > best) newest = i, best = seq;
    }
    if (newest < 0) {
        if (!sector_open(0, 1)) goto fail;
        ESP_LOGI(TAG, "%d sectors, empty: started", s_n);
        return true;
    }
    s_cur = newest;
    s_seq = best;
    int count;
    if (!find_end(&count)) goto fail;
    ESP_LOGI(TAG, "%d sectors (%d used), writing sector %d (seq %lu) at %lu, %d records in it", s_n, used, s_cur,
             (unsigned long)s_seq, (unsigned long)s_off, count);
    return true;
fail:
    ESP_LOGE(TAG, "flash error: not logging");
    s_part = NULL;
    return false;
}

bool tlog_append(const uint8_t *rec, uint8_t len)
{
    if (!s_part || len == 0 || len > TLOG_REC_MAX) return false;
    if (s_off + 1 + len > SECTOR && !sector_open((s_cur + 1) % s_n, s_seq + 1)) {
        ESP_LOGE(TAG, "can't open the next sector");
        return false;
    }
    // Length and body in one write; a power loss part way is caught by find_end's checks (mostly).
    uint8_t b[1 + TLOG_REC_MAX];
    b[0] = len;
    memcpy(b + 1, rec, len);
    if (esp_partition_write(s_part, (size_t)s_cur * SECTOR + s_off, b, 1 + len) != ESP_OK) return false;
    s_off += 1 + len;
    return true;
}

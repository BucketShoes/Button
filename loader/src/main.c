// The BLE update loader (design/update.md): the factory app. The bootloader starts it when otadata picks no app: the
// app asked for it (src/update.c blanks otadata), or a new app was reset during its trial, or its image is broken.
// It takes an app image over BLE from docs/update.html, writes it to the app partition and starts it, on trial.
// With nobody connected for WAIT_MS it starts the app it has, or, without a good one, switches off. Holding the lid does
// the same at once.
//
// Two tasks: NimBLE's host task takes what the page writes (chunks go into a stream buffer), and the main task does
// everything else (the flash, starting the app, sleeping). The fields of s_st are shared, under s_mu.
#include <stdio.h>
#include <string.h>
#include "board.h"
#include "display.h"
#include "gatt_table.h"
#include "driver/rtc_io.h"
#include "esp_private/periph_ctrl.h"
#include "esp_app_desc.h"
#include "esp_app_format.h"
#include "esp_flash.h"
#include "esp_image_format.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_rom_crc.h"
#include "esp_rom_sys.h"
#include "esp_sleep.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"
#include "hal/usb_serial_jtag_ll.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "lz.h"
#include "nvs_flash.h"
#include "sense.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"
#include "update_desc.h"

static const char *TAG = "loader";

#define WAIT_MS      (3 * 60 * 1000)   // nobody connected for this long: on to the app, or off without a good one
#define MAX_MS       (30 * 60 * 1000)  // the same after this long, whoever is connected
#define DATA_IDLE_MS (20 * 1000)       // an update with no data for this long has failed
#define HOLD_MS      3000              // the lid (or BOOT) held this long: the same at once
#define BLOCK        4096
#define RX_BUF       (40 * 1024)       // more than the page's window (docs/update.js: 24 KB past `written`)
#define BATT_LOW_MV  3500              // as the app's levels (src/main.c)
#define BATT_DEAD_MV 3300

enum { ST_IDLE = 0, ST_STARTING, ST_RECEIVING, ST_CHECKING, ST_DONE, ST_FAILED };
enum {
    E_OK = 0,
    E_NOT_IMAGE = 1,   // not an app image, or not one of this firmware's
    E_CHIP = 2,        // for another chip
    E_BOARD = 3,       // for another board
    E_SIZE = 4,        // larger than the app partition, or too short
    E_FLASH = 5,       // an erase or write failed
    E_VERIFY = 6,      // all there, but the image's own checks (SHA-256) refuse it
    E_STOPPED = 7,     // the page stopped it, or the link went
    E_TIMEOUT = 8,     // no data for DATA_IDLE_MS
};
enum { OP_BEGIN = 1, OP_STOP = 2, OP_START_APP = 3, OP_READ = 4, OP_WRITE = 5 };
enum { REQ_NONE = 0, REQ_BEGIN, REQ_STOP, REQ_START_APP, REQ_READ, REQ_WRITE };

// The data partitions the page may read (OP_READ) or write (OP_WRITE), by subtype. Never the app's, the loader's own or
// otadata: a mistake there would leave nothing that starts.
static const struct {
    uint8_t sub;
    bool read, write;
} PARTS[] = {
    {0x42, true, false},  // scanlog (src/slog.c)
    {0x40, false, true},  // audio (src/audio.c): one clip
    {0x41, true, false},  // timeline (src/tlog.c)
    {0x02, true, false},  // nvs: the settings, the hardware record
    {0x03, true, false},  // coredump
    {0x43, true, false},  // wdtdump (src/diag.c)
};
#define SUB_FLASH 0xF0  // the whole flash, by address
#define SUB_RTC 0xF1    // LP RAM: the app's records there (diagnostics, wake log, the game), as a restart left them
#define RTC_AT 0x50000000
#define RTC_LEN 16384
// What's sent back for a read, notified on the control characteristic beside the status (whose first byte is its state,
// under 0x80): u8 FR_DATA, u32 offset, bytes; u8 FR_BLANK, u32 offset, u32 bytes that are all 0xFF; u8 FR_END, u32
// offset reached (all ones: refused). When asked for packed (READ_PACKED), each PACK_BLOCK of it, where that's shorter: u8
// FR_PACKED, u32 offset, u16 the block packed (lz.h), u16 where these bytes are in that, bytes; the last completes it.
enum { FR_DATA = 0x80, FR_END = 0x81, FR_BLANK = 0x82, FR_PACKED = 0x83 };
#define READ_PACKED 1            // OP_READ's flags (u8, from 2026-12-31: a page looks for "lz" in the info first)
#define PACK_BLOCK (16 * 1024)

typedef struct {
    uint8_t state, err;
    uint8_t resend;    // goes up when data came out of order or didn't fit: send again from `next`
    uint8_t app_ok;    // the app partition holds an app that passes its checks
    uint32_t size;     // the image's size, from OP_BEGIN
    uint32_t next;     // the next offset wanted
    uint32_t written;  // bytes in flash
} status_t;
#define STATUS_LEN 16

static SemaphoreHandle_t s_mu;
static status_t s_st;                  // under s_mu
static uint8_t s_req;                  // under s_mu: the last thing asked, for the main task
static uint32_t s_req_size;            // under s_mu
static uint8_t s_req_sub;              // under s_mu: OP_READ, OP_WRITE: which partition
static uint32_t s_req_arg;             // under s_mu: OP_READ's offset, OP_WRITE's CRC-32
static uint8_t s_req_flags;            // under s_mu: OP_READ's READ_*
static bool s_asked;                   // under s_mu: this gap in the data has had its resend
static volatile uint32_t s_last_ms;    // the last data, command, connection or disconnection
static StreamBufferHandle_t s_rx;
static TaskHandle_t s_main;
static volatile int s_conn = -1;
static uint16_t s_node;
static const esp_partition_t *s_app;
static bool s_crashed;                 // the app was reset during its trial

static uint32_t now_ms(void) { return (uint32_t)(esp_timer_get_time() / 1000); }
static void lock(void) { xSemaphoreTake(s_mu, portMAX_DELAY); }
static void unlock(void) { xSemaphoreGive(s_mu); }

// ---- BLE ---------------------------------------------------------------------------
// The app's table (gatt_table.h), whose own service is 01; the loader's is 20.
static const ble_uuid128_t SVC_UUID = BTN_UUID(LDR_SVC);
static uint16_t gatt_h[GATT_CHR_N];  // value handles, by CHR_*

// For the app, which reads it off the partition: this loader has the app's address and table.
const __attribute__((section(".rodata_custom_desc"), used)) update_desc_t LOADER_DESC = {
    .magic = LOADER_DESC_MAGIC,
    .board = BOARD_ENV,
};

static void put32(uint8_t *p, uint32_t v) { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }
static uint32_t get32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

static void status_bytes(uint8_t b[STATUS_LEN])
{
    lock();
    status_t s = s_st;
    unlock();
    b[0] = s.state;
    b[1] = s.err;
    b[2] = s.resend;
    b[3] = s.app_ok;
    put32(b + 4, s.size);
    put32(b + 8, s.next);
    put32(b + 12, s.written);
}

static void notify(void)
{
    int conn = s_conn;
    if (conn < 0) return;
    uint8_t b[STATUS_LEN];
    status_bytes(b);
    // The page goes by these, so one that finds no buffer is tried again for a while.
    for (int i = 0; i < 20; i++) {
        struct os_mbuf *om = ble_hs_mbuf_from_flat(b, sizeof b);
        if (om && ble_gatts_notify_custom((uint16_t)conn, gatt_h[CHR_LDR_CTL], om) == 0) return;
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    ESP_LOGW(TAG, "a status didn't go out");
}

// A data partition from PARTS that allows what's asked, or NULL.
static const esp_partition_t *part_of(uint8_t sub, bool read, bool write)
{
    for (int i = 0; i < (int)(sizeof PARTS / sizeof PARTS[0]); i++)
        if (PARTS[i].sub == sub && (!read || PARTS[i].read) && (!write || PARTS[i].write))
            return esp_partition_find_first(ESP_PARTITION_TYPE_DATA, (esp_partition_subtype_t)sub, NULL);
    return NULL;
}

// What the page shows and checks: one value a line. (The last three: it has the app's address; when
// its app was built; the partitions it reads and writes, as subtype, r, w and size.)
static int info_text(uint16_t conn, char *b, size_t max)
{
    esp_app_desc_t d;
    bool have = esp_ota_get_partition_description(s_app, &d) == ESP_OK;
    lock();
    bool ok = s_st.app_ok;
    unlock();
    int n = snprintf(b, max, "%s\n%04X\n%s\n%s\n%s\n%lu\n%u\n%d\n1\n%s %s\n", BOARD_ENV, s_node, esp_app_get_description()->version,
                     have && ok ? d.version : "-", !ok ? "none" : s_crashed ? "crashed" : "ok", (unsigned long)s_app->size,
                     ble_att_mtu(conn), (int)esp_reset_reason(), have && ok ? d.date : "", have && ok ? d.time : "");
    for (int i = 0; i < (int)(sizeof PARTS / sizeof PARTS[0]) && n < (int)max; i++) {
        const esp_partition_t *p = part_of(PARTS[i].sub, false, false);
        if (p && n < (int)max) n += snprintf(b + n, max - n, "%02x%s%s:%lu ", PARTS[i].sub, PARTS[i].read ? "r" : "", PARTS[i].write ? "w" : "", (unsigned long)p->size);
    }
    uint32_t flash = 0;
    esp_flash_get_size(NULL, &flash);
    if (n < (int)max) n += snprintf(b + n, max - n, "%02xr:%lu %02xr:%d lz", SUB_FLASH, (unsigned long)flash, SUB_RTC, RTC_LEN);
    return n < (int)max ? n : (int)max - 1;
}

static int on_data(struct os_mbuf *om)
{
    static uint8_t b[600];  // (host task only)
    uint16_t n = 0;
    if (ble_hs_mbuf_to_flat(om, b, sizeof b, &n) || n < 5) return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    uint32_t off = get32(b);
    n -= 4;
    s_last_ms = now_ms();
    bool ask = false;
    lock();
    if (s_st.state == ST_RECEIVING) {
        if (off == s_st.next && off + n <= s_st.size && xStreamBufferSpacesAvailable(s_rx) >= n) {
            xStreamBufferSend(s_rx, b + 4, n, 0);
            s_st.next += n;
            s_asked = false;
        } else if (!s_asked) {
            // Chunks already on their way after the gap are dropped too: asked once, until the right one comes.
            s_asked = ask = true;
            s_st.resend++;
        }
    }
    unlock();
    if (ask) notify();
    return 0;
}

static int on_ctl(struct os_mbuf *om)
{
    uint8_t b[16];
    uint16_t n = 0;
    if (ble_hs_mbuf_to_flat(om, b, sizeof b, &n) || n < 1) return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    uint8_t req = b[0] == OP_BEGIN && n == 5 ? REQ_BEGIN : b[0] == OP_STOP ? REQ_STOP : b[0] == OP_START_APP ? REQ_START_APP
                  : b[0] == OP_READ && (n == 10 || n == 11) ? REQ_READ : b[0] == OP_WRITE && n == 10 ? REQ_WRITE : REQ_NONE;
    if (!req) return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    s_last_ms = now_ms();
    lock();
    s_req = req;
    if (req == REQ_READ) {  // u8 subtype, u32 offset, u32 bytes, u8 flags (none: 0)
        s_req_flags = n > 10 ? b[10] : 0;
        s_req_sub = b[1];
        s_req_arg = get32(b + 2);
        s_req_size = get32(b + 6);
    }
    if (req == REQ_BEGIN || req == REQ_WRITE) {  // u32 bytes; a partition's: u8 subtype, u32 bytes, u32 CRC-32
        s_req_size = get32(b + (req == REQ_WRITE ? 2 : 1));
        s_req_sub = req == REQ_WRITE ? b[1] : 0;
        s_req_arg = req == REQ_WRITE ? get32(b + 6) : 0;
        // From here no data is taken until the main task is ready for it (its notify says so).
        s_st = (status_t){.state = ST_STARTING, .resend = s_st.resend, .app_ok = s_st.app_ok, .size = s_req_size};
    }
    unlock();
    xTaskNotifyGive(s_main);
    return 0;
}

static int chr_access(uint16_t conn, uint16_t attr, struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    int which = (int)(intptr_t)arg;
    if (which < CHR_LDR_INFO) {
        // The app's: the control page, connecting again by itself to a button it knows. It would keep the update
        // page out (there's one connection), so it's let go of.
        ESP_LOGI(TAG, "conn %d wants the app: dropping it", conn);
        ble_gap_terminate(conn, BLE_ERR_REM_USER_CONN_TERM);
        return BLE_ATT_ERR_UNLIKELY;
    }
    if (ctxt->op == BLE_GATT_ACCESS_OP_WRITE_CHR) return which == CHR_LDR_DATA ? on_data(ctxt->om) : on_ctl(ctxt->om);
    if (ctxt->op != BLE_GATT_ACCESS_OP_READ_CHR) return BLE_ATT_ERR_UNLIKELY;
    static char b[320];  // (host task only)
    int n = STATUS_LEN;
    if (which == CHR_LDR_INFO) n = info_text(conn, b, sizeof b);
    else status_bytes((uint8_t *)b);
    return os_mbuf_append(ctxt->om, b, n) ? BLE_ATT_ERR_INSUFFICIENT_RES : 0;
}

static const struct ble_gatt_svc_def SVCS[] = GATT_TABLE;

static void advertise(void);

static int gap_event(struct ble_gap_event *ev, void *arg)
{
    switch (ev->type) {
    case BLE_GAP_EVENT_CONNECT:
        s_last_ms = now_ms();
        if (ev->connect.status) {
            advertise();
            break;
        }
        s_conn = ev->connect.conn_handle;
        ESP_LOGI(TAG, "connected");
        ble_gap_set_data_len(ev->connect.conn_handle, 251, 2120);
        // 2M alone: offered 1M as well, the other end may keep to it. One without 2M stays on 1M.
        int rc = ble_gap_set_prefered_le_phy(ev->connect.conn_handle, BLE_GAP_LE_PHY_2M_MASK, BLE_GAP_LE_PHY_2M_MASK, 0);
        if (rc) ESP_LOGW(TAG, "asking for 2M: %d", rc);
        // 7.5-15 ms, and a 5 s supervision timeout: the phone is next to it.
        struct ble_gap_upd_params p = {.itvl_min = 6, .itvl_max = 12, .supervision_timeout = 500};
        ble_gap_update_params(ev->connect.conn_handle, &p);
        break;
    case BLE_GAP_EVENT_DISCONNECT:
        ESP_LOGI(TAG, "disconnected (0x%x)", ev->disconnect.reason);
        s_conn = -1;
        s_last_ms = now_ms();
        lock();
        if (s_st.state == ST_STARTING || s_st.state == ST_RECEIVING) s_req = REQ_STOP;
        unlock();
        xTaskNotifyGive(s_main);
        advertise();
        break;
    case BLE_GAP_EVENT_MTU:
        ESP_LOGI(TAG, "mtu %d", ev->mtu.value);
        break;
    case BLE_GAP_EVENT_PHY_UPDATE_COMPLETE:
        ESP_LOGI(TAG, "phy tx %d rx %d (status %d)", ev->phy_updated.tx_phy, ev->phy_updated.rx_phy, ev->phy_updated.status);
        break;
    default:
        break;
    }
    return 0;
}

static void advertise(void)
{
    struct ble_hs_adv_fields f = {.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP, .uuids128 = &SVC_UUID,
                                  .num_uuids128 = 1, .uuids128_is_complete = 1};
    const char *name = ble_svc_gap_device_name();
    struct ble_hs_adv_fields r = {.name = (const uint8_t *)name, .name_len = (uint8_t)strlen(name), .name_is_complete = 1};
    struct ble_gap_adv_params p = {.conn_mode = BLE_GAP_CONN_MODE_UND, .disc_mode = BLE_GAP_DISC_MODE_GEN,
                                   .itvl_min = 160, .itvl_max = 240};  // 100-150 ms
    int rc = ble_gap_adv_set_fields(&f);
    if (!rc) rc = ble_gap_adv_rsp_set_fields(&r);
    if (!rc) rc = ble_gap_adv_start(BLE_OWN_ADDR_PUBLIC, NULL, BLE_HS_FOREVER, &p, gap_event, NULL);
    if (rc && rc != BLE_HS_EALREADY) ESP_LOGE(TAG, "advertising: %d", rc);
}

static void on_sync(void) { advertise(); }

static void host_task(void *arg)
{
    nimble_port_run();
    nimble_port_freertos_deinit();
}

static void ble_start(void)
{
    // The app's address (the chip's own), so the page reaches it with the device it was given for the app, and the
    // app's table, as a phone remembers that by the address (gatt_table.h). Only the advert differs: the loader's
    // service, so other buttons don't take it for one, and its name.
    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_BT);
    s_node = (uint16_t)(mac[4] << 8 | mac[5]);
    ESP_ERROR_CHECK(nimble_port_init());
    ble_hs_cfg.sync_cb = on_sync;
    ble_svc_gap_init();
    ble_svc_gatt_init();
    ESP_ERROR_CHECK(ble_gatts_count_cfg(SVCS));
    ESP_ERROR_CHECK(ble_gatts_add_svcs(SVCS));
    char name[16];
    snprintf(name, sizeof name, "Update %04X", s_node);
    ble_svc_gap_device_name_set(name);
    ble_att_set_preferred_mtu(517);
    nimble_port_freertos_init(host_task);
    ESP_LOGI(TAG, "advertising as \"%s\"", name);
}

// ---- the app partition ---------------------------------------------------------------

// The app partition holds a whole image (its SHA-256 is right).
static bool app_ok(void)
{
    esp_partition_pos_t pos = {.offset = s_app->address, .size = s_app->size};
    esp_image_metadata_t m;
    return esp_image_verify(ESP_IMAGE_VERIFY_SILENT, &pos, &m) == ESP_OK;
}

// No app chosen: the bootloader starts the loader.
static esp_err_t choose_loader(void)
{
    const esp_partition_t *p = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_OTA, NULL);
    return p ? esp_partition_erase_range(p, 0, p->size) : ESP_ERR_NOT_FOUND;
}

// Restart into the app, on trial. Returns only if it can't be.
static void start_app(void)
{
    // (blank first: an entry left from a trial that failed would sit beside the new one)
    esp_err_t err = choose_loader();
    if (err == ESP_OK) err = esp_ota_set_boot_partition(s_app);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "the app can't be started: %s", esp_err_to_name(err));
        return;
    }
    ESP_LOGW(TAG, "starting the app");
    int conn = s_conn;
    if (conn >= 0) ble_gap_terminate((uint16_t)conn, BLE_ERR_REM_USER_CONN_TERM);
    vTaskDelay(pdMS_TO_TICKS(300));  // (so the phone sees it go, rather than waiting out the supervision timeout)
    esp_restart();
}

// The start of an image: E_OK if it's this firmware, for this chip and board.
static uint8_t check_head(const uint8_t *b, size_t n)
{
    esp_image_header_t h;
    esp_app_desc_t d;
    update_desc_t u;
    if (n < UPDATE_DESC_OFFSET + sizeof u) return E_SIZE;
    memcpy(&h, b, sizeof h);
    memcpy(&d, b + sizeof h + sizeof(esp_image_segment_header_t), sizeof d);
    memcpy(&u, b + UPDATE_DESC_OFFSET, sizeof u);
    if (h.magic != ESP_IMAGE_HEADER_MAGIC || d.magic_word != ESP_APP_DESC_MAGIC_WORD) return E_NOT_IMAGE;
    if (h.chip_id != CONFIG_IDF_FIRMWARE_CHIP_ID) return E_CHIP;
    if (memcmp(u.magic, UPDATE_DESC_MAGIC, sizeof u.magic)) return E_NOT_IMAGE;
    if (strncmp(u.board, BOARD_ENV, sizeof u.board)) return E_BOARD;
    return E_OK;
}

// ---- the update (main task) -------------------------------------------------------------
static esp_ota_handle_t s_ota;
static bool s_ota_open;
static uint8_t s_block[BLOCK];
static size_t s_block_n;
static const esp_partition_t *s_part;  // being written: a data partition, or NULL for the app
static uint32_t s_part_crc;            // what it should come to
static uint8_t s_part_head[4];         // its first bytes, written last: cut off part way, it has no header

static void tend(void);

static void finish(uint8_t state, uint8_t err)
{
    if (s_ota_open) esp_ota_abort(s_ota);
    s_ota_open = false;
    s_block_n = 0;
    bool ok = app_ok();  // (one refused by its first block leaves the old app as it was)
    lock();
    s_st.state = state;
    s_st.err = err;
    s_st.app_ok = ok;
    unlock();
    if (err) ESP_LOGW(TAG, "update failed: %d (app %s)", err, ok ? "still there" : "gone");
    notify();
}

static void begin(void)
{
    if (s_ota_open) esp_ota_abort(s_ota);
    s_ota_open = false;
    s_block_n = 0;
    lock();
    uint32_t size = s_req_size;
    s_part_crc = s_req_arg;
    s_part = s_req_sub ? part_of(s_req_sub, false, true) : NULL;
    bool fits = s_req_sub ? s_part && size > sizeof s_part_head && size <= s_part->size : size >= BLOCK && size <= s_app->size;
    if (fits) {
        // (state is ST_STARTING, so the host task isn't writing to it)
        xStreamBufferReset(s_rx);
        s_asked = false;
        s_st.next = s_st.written = 0;
        s_st.state = ST_RECEIVING;
    }
    unlock();
    if (!fits) {
        finish(ST_FAILED, E_SIZE);
        return;
    }
    ESP_LOGI(TAG, "update: %lu bytes", (unsigned long)size);
    s_last_ms = now_ms();
    notify();
}

// A block for a data partition. The whole is read back at the end.
static esp_err_t part_write(uint32_t at, bool last)
{
    esp_err_t err = esp_partition_erase_range(s_part, at, BLOCK);
    size_t skip = 0;
    if (at == 0) {
        skip = sizeof s_part_head;
        memcpy(s_part_head, s_block, skip);
    }
    if (err == ESP_OK) err = esp_partition_write(s_part, at + skip, s_block + skip, s_block_n - skip);
    if (err == ESP_OK && last) err = esp_partition_write(s_part, 0, s_part_head, sizeof s_part_head);
    return err;
}
static bool part_check(uint32_t size)
{
    uint32_t crc = 0;
    for (uint32_t at = 0; at < size; at += BLOCK) {
        size_t n = size - at < BLOCK ? size - at : BLOCK;
        if (esp_partition_read(s_part, at, s_block, n) != ESP_OK) return false;
        crc = esp_rom_crc32_le(crc, s_block, n);
    }
    if (crc == s_part_crc) return true;
    ESP_LOGW(TAG, "read back as %08lx, not %08lx", (unsigned long)crc, (unsigned long)s_part_crc);
    esp_partition_erase_range(s_part, 0, BLOCK);
    return false;
}

// Reads a partition out to the page, as fast as the link takes it.
static bool send_frame(const uint8_t *b, size_t n)
{
    for (uint32_t t0 = now_ms(); now_ms() - t0 < 5000;) {
        int conn = s_conn;
        if (conn < 0) return false;
        if (os_msys_num_free() > 16) {  // (some left for what comes in)
            struct os_mbuf *om = ble_hs_mbuf_from_flat(b, (uint16_t)n);
            if (om && ble_gatts_notify_custom((uint16_t)conn, gatt_h[CHR_LDR_CTL], om) == 0) return true;
        }
        vTaskDelay(1);
    }
    return false;
}
// What a read takes from: a data partition, the flash or LP RAM. Its size (0: not to be read).
static uint32_t source_size(uint8_t sub)
{
    uint32_t n = 0;
    if (sub == SUB_FLASH) return esp_flash_get_size(NULL, &n) == ESP_OK ? n : 0;
    if (sub == SUB_RTC) return RTC_LEN;
    const esp_partition_t *p = part_of(sub, true, false);
    return p ? p->size : 0;
}
static bool source_read(uint8_t sub, uint32_t at, uint8_t *b, size_t n)
{
    if (sub == SUB_FLASH) return esp_flash_read(NULL, b, at, n) == ESP_OK;
    if (sub == SUB_RTC) {
        const volatile uint32_t *w = (const volatile uint32_t *)(RTC_AT + at);  // (in whole words)
        for (size_t i = 0; i + 4 <= n; i += 4) put32(b + i, w[i / 4]);
        return true;
    }
    const esp_partition_t *p = part_of(sub, true, false);
    return p && esp_partition_read(p, at, b, n) == ESP_OK;
}
static void read_out(void)
{
    lock();
    uint32_t at = s_req_arg, end = s_req_arg + s_req_size;
    uint8_t sub = s_req_sub;
    bool packed = s_req_flags & READ_PACKED;
    unlock();
    uint32_t size = source_size(sub);
    static uint8_t f[512], raw[PACK_BLOCK], pk[LZ_ROOM(PACK_BLOCK)];
    static uint16_t hash[LZ_HASH_N];
    size_t block = packed ? PACK_BLOCK : BLOCK;
    int conn = s_conn;
    if (conn < 0) return;
    if (!size || end < at || end > size || at % 4 || s_ota_open) {
        f[0] = FR_END;
        put32(f + 1, UINT32_MAX);
        send_frame(f, 5);
        return;
    }
    // 495: with its headers, exactly two full radio packets.
    size_t room = ble_att_mtu((uint16_t)conn) - 3;
    if (room > 495) room = 495;
    while (at < end) {
        tend();
        lock();
        bool other = s_req != REQ_NONE;
        unlock();
        if (other || s_conn != conn) return;  // (stopped, or asked for something else)
        size_t n = block - at % block;
        if (n > end - at) n = end - at;
        if (!source_read(sub, at, raw, n)) break;
        size_t k = 0;
        while (k < n && raw[k] == 0xFF) k++;
        size_t pn = k < n && packed ? lz_pack(raw, n, pk, hash) : n;
        put32(f + 1, at);
        if (k == n) {
            f[0] = FR_BLANK;
            put32(f + 5, n);
            if (!send_frame(f, 9)) return;
        } else if (pn < n) {
            f[0] = FR_PACKED;
            f[5] = (uint8_t)pn, f[6] = (uint8_t)(pn >> 8);
            for (k = 0; k < pn; k += room - 9) {
                size_t m = pn - k < room - 9 ? pn - k : room - 9;
                f[7] = (uint8_t)k, f[8] = (uint8_t)(k >> 8);
                memcpy(f + 9, pk + k, m);
                if (!send_frame(f, 9 + m)) return;
            }
        } else {
            f[0] = FR_DATA;
            for (k = 0; k < n; k += room - 5) {
                size_t m = n - k < room - 5 ? n - k : room - 5;
                put32(f + 1, at + k);
                memcpy(f + 5, raw + k, m);
                if (!send_frame(f, 5 + m)) return;
            }
        }
        at += n;
        s_last_ms = now_ms();
    }
    f[0] = FR_END;
    put32(f + 1, at);
    send_frame(f, 5);
}

// Writes what has come. Called while receiving.
static void receive(void)
{
    lock();
    uint32_t size = s_st.size, written = s_st.written;
    unlock();
    size_t want = size - written < BLOCK ? size - written : BLOCK;
    s_block_n += xStreamBufferReceive(s_rx, s_block + s_block_n, want - s_block_n, pdMS_TO_TICKS(50));
    if (s_block_n < want) {
        if (now_ms() - s_last_ms > DATA_IDLE_MS) finish(ST_FAILED, E_TIMEOUT);
        return;
    }
    if (!s_part && !s_ota_open) {
        uint8_t bad = check_head(s_block, s_block_n);
        if (bad) {
            finish(ST_FAILED, bad);
            return;
        }
        // From here the old app is gone: until the new one is whole, every start is the loader's.
        esp_err_t err = choose_loader();
        if (err == ESP_OK) err = esp_ota_begin(s_app, OTA_WITH_SEQUENTIAL_WRITES, &s_ota);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "begin: %s", esp_err_to_name(err));
            finish(ST_FAILED, E_FLASH);
            return;
        }
        s_ota_open = true;
        s_crashed = false;
        lock();
        s_st.app_ok = false;
        unlock();
    }
    esp_err_t err = s_part ? part_write(written, written + s_block_n == size) : esp_ota_write(s_ota, s_block, s_block_n);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "write at %lu: %s", (unsigned long)written, esp_err_to_name(err));
        finish(ST_FAILED, E_FLASH);
        return;
    }
    written += s_block_n;
    s_block_n = 0;
    bool all = written == size;
    lock();
    s_st.written = written;
    if (all) s_st.state = ST_CHECKING;
    unlock();
    notify();
    if (!all) return;
    if (s_part) {
        bool ok = part_check(size);
        finish(ok ? ST_DONE : ST_FAILED, ok ? E_OK : E_VERIFY);
        return;
    }
    err = esp_ota_end(s_ota);  // (checks the image: its SHA-256 and layout)
    s_ota_open = false;
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "check: %s", esp_err_to_name(err));
        finish(ST_FAILED, E_VERIFY);
        return;
    }
    finish(ST_DONE, E_OK);
    vTaskDelay(pdMS_TO_TICKS(500));  // (the status goes out)
    start_app();
    finish(ST_FAILED, E_FLASH);
}

// ---- power -----------------------------------------------------------------------------

static void pins_init(void)
{
    // The LP pads held through a deep sleep (the app's or ours), back to the digital pins, as the app does.
    for (int i = 0; i <= 7; i++) {
        rtc_gpio_hold_dis((gpio_num_t)i);
        rtc_gpio_deinit((gpio_num_t)i);
    }
    board_init();
    // On the USB bus, so a PC can always reach it: the app lets go of D+ when it may light-sleep (usb_bus in
    // src/main.c), which lasts through a software restart.
    PERIPH_RCC_ATOMIC() {
        usb_serial_jtag_ll_enable_bus_clock(true);
    }
    const usb_serial_jtag_pull_override_vals_t pulls = {.dp_pu = true};
    usb_serial_jtag_ll_phy_enable_pull_override(&pulls);
    usb_serial_jtag_ll_phy_disable_pull_override();
#if BOARD_HAS_STAT_LED
    gpio_config_t led = {.pin_bit_mask = 1ULL << PIN_STAT_LED, .mode = GPIO_MODE_OUTPUT};
    gpio_config(&led);
    gpio_set_level(PIN_STAT_LED, STAT_LED_LEVEL(0));
#endif
#if BOARD_HAS_PWR_EN
    gpio_config_t io = {.pin_bit_mask = 1ULL << PIN_PWR_EN, .mode = GPIO_MODE_OUTPUT};
    gpio_config(&io);
    gpio_set_drive_capability(PIN_PWR_EN, GPIO_DRIVE_CAP_0);
    gpio_set_level(PIN_PWR_EN, 0);
#endif
#if BOARD_HAS_VBUS_SENSE
    gpio_intr_disable(PIN_VBUS_SENSE);  // (the app's, armed through the restart: one without its own fix hangs on it)
#endif
    const gpio_num_t sw[4] = {PIN_FACE1, PIN_FACE2, PIN_FACE3, PIN_BOOT};
    for (int i = 0; i < 4; i++) {
        if (sw[i] < 0) continue;
        gpio_config_t in = {.pin_bit_mask = 1ULL << sw[i], .mode = GPIO_MODE_INPUT, .pull_up_en = GPIO_PULLUP_ENABLE};
        gpio_config(&in);
    }
}

// PWR_EN on: the displays, and VSYS's divider. Raised slowly (through the pull-up first) for the reasons above
// pwr_en_write in src/main.c. Before the radio starts, and left on until the end.
static void rails_on(void)
{
#if BOARD_HAS_PWR_EN
    gpio_set_direction(PIN_PWR_EN, GPIO_MODE_INPUT);
    gpio_pullup_en(PIN_PWR_EN);
    gpio_set_level(PIN_PWR_EN, 1);
    esp_rom_delay_us(300);
    gpio_set_direction(PIN_PWR_EN, GPIO_MODE_OUTPUT);
    gpio_pullup_dis(PIN_PWR_EN);
    vTaskDelay(pdMS_TO_TICKS(50));
#endif
    display_init();
}

// The displays, top and bottom: up to 4 letters each.
static void show(const char *top, const char *bottom)
{
    uint8_t seg[4];
    display_text(seg, top);
    display_set(0, seg, 2);
    display_text(seg, bottom);
    display_set(1, seg, 2);
}

// The cell's voltage (mV) with the rails on, SENSE_ERR on a board that can't read it.
static int battery_mv(int samples)
{
#if BOARD_HAS_VSYS_SENSE
    return sense_vsys_mv_n(samples);
#else
    return SENSE_ERR;
#endif
}

// The lid or BOOT, held down now.
static bool pressed(void)
{
    const gpio_num_t pin[4] = {PIN_FACE1, PIN_FACE2, PIN_FACE3, PIN_BOOT};
    for (int i = 0; i < 4; i++)
        if (pin[i] >= 0 && !gpio_get_level(pin[i])) return true;
    return false;
}

// Off: deep sleep, with no app to start. Wakes (into the loader again) on a lid press or USB appearing; on a dead battery
// only on USB appearing, or if USB is already there, on a timer, to see whether it has charged. The radio must be off.
#define CAN_SLEEP (BOARD_HAS_VBUS_SENSE && BOARD_LID_WAKES_DEEP)  // (nothing would wake the other boards)
#define DEAD_USB_MS (15 * 60 * 1000)
static void sleep_now(bool dead)
{
#if BOARD_HAS_VBUS_SENSE && BOARD_LID_WAKES_DEEP
    const gpio_num_t face[3] = {PIN_FACE1, PIN_FACE2, PIN_FACE3};
    bool usb = sense_vbus_present();
    ESP_LOGW(TAG, "off until %s", dead ? "it's charged" : "a lid press or USB");
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
#if BOARD_HAS_STAT_LED
    gpio_set_level(PIN_STAT_LED, STAT_LED_LEVEL(0));
#endif
    rtc_gpio_isolate(PIN_PWR_EN);  // (its 100k pull-down holds it low)
    rtc_gpio_isolate(PIN_VSYS_SENSE);
    rtc_gpio_isolate(PIN_PEDAL1);
    rtc_gpio_isolate(PIN_PEDAL2);
    rtc_gpio_init(PIN_VBUS_SENSE);
    rtc_gpio_set_direction(PIN_VBUS_SENSE, RTC_GPIO_MODE_INPUT_ONLY);
    rtc_gpio_pullup_dis(PIN_VBUS_SENSE);
    rtc_gpio_pulldown_dis(PIN_VBUS_SENSE);
    rtc_gpio_hold_en(PIN_VBUS_SENSE);
    uint64_t lid = 0, held = 0;
    for (int i = 0; i < 3; i++) {
        if (dead) {
            rtc_gpio_isolate(face[i]);
            continue;
        }
        rtc_gpio_init(face[i]);
        rtc_gpio_set_direction(face[i], RTC_GPIO_MODE_INPUT_ONLY);
        rtc_gpio_pullup_en(face[i]);
        rtc_gpio_pulldown_dis(face[i]);
        esp_rom_delay_us(100);
        if (rtc_gpio_get_level(face[i])) lid |= 1ULL << face[i];
        else held |= 1ULL << face[i];  // (closed now: wakes on opening instead, as in the app, not at once)
        rtc_gpio_hold_en(face[i]);
    }
    if (lid) esp_sleep_enable_ext1_wakeup_io(lid, ESP_EXT1_WAKEUP_ANY_LOW);
    if (held) esp_sleep_enable_ext1_wakeup_io(held, ESP_EXT1_WAKEUP_ANY_HIGH);
    if (!usb) esp_sleep_enable_ext1_wakeup_io(1ULL << PIN_VBUS_SENSE, ESP_EXT1_WAKEUP_ANY_HIGH);
    else if (dead) esp_sleep_enable_timer_wakeup((uint64_t)DEAD_USB_MS * 1000);
    esp_deep_sleep_start();
#else
    (void)dead;
#endif
}

// Off, from the running loader: says so, and stops the radio first.
static void go_off(void)
{
    if (!CAN_SLEEP) return;
    if (s_ota_open) esp_ota_abort(s_ota);
    s_ota_open = false;
    show("oFF", "");
    int conn = s_conn;
    if (conn >= 0) ble_gap_terminate((uint16_t)conn, BLE_ERR_REM_USER_CONN_TERM);
    vTaskDelay(pdMS_TO_TICKS(1000));
    nimble_port_stop();
    nimble_port_deinit();
    show("", "");
    sleep_now(false);
}

// Out of the loader: into the app if there's a good one, else off. An app that was reset during its trial only when asked
// for by hand (or on a board that can't switch off), or the two could go round and round until the cell is flat.
static void leave(bool by_hand)
{
    if (app_ok() && (by_hand || !s_crashed || !CAN_SLEEP)) start_app();
    go_off();
}

// Every pass, whatever else is going on: the lid's hold, and the longest it runs. The battery isn't looked at once it has
// started (it only starts above BATT_LOW_MV, or on USB).
static void tend(void)
{
    static bool seen_open;  // (a press that woke it isn't a hold)
    static uint32_t down_at, start;
    uint32_t now = now_ms();
    if (!pressed()) {
        seen_open = true;
        down_at = 0;
    } else if (seen_open && !down_at) {
        down_at = now | 1;
    } else if (seen_open && now - down_at >= HOLD_MS) {
        bool app = app_ok();
        ESP_LOGW(TAG, "held: %s", app ? "starting the app" : "off");
        show(app ? "APP" : "oFF", "");
        for (int i = 0; i < 100 && pressed(); i++) vTaskDelay(pdMS_TO_TICKS(50));  // (let go first, or the app sees a hold)
        leave(true);
        show("bLE", "OtA");  // (a board that can't switch off)
        seen_open = false;
        s_last_ms = now_ms();
    }
    if (now - start < MAX_MS) return;
    ESP_LOGW(TAG, "%d min: leaving", MAX_MS / 60000);
    leave(false);
    start = now;  // (a board that can't switch off)
}

void app_main(void)
{
    s_main = xTaskGetCurrentTaskHandle();
    s_mu = xSemaphoreCreateMutex();
    s_rx = xStreamBufferCreate(RX_BUF, 1);
    pins_init();
    sense_init();
    // NVS: the unit's hardware record (the XIAO's antenna) and the radio's calibration. Never erased here: the
    // settings are the app's.
    if (nvs_flash_init() != ESP_OK) ESP_LOGW(TAG, "NVS isn't readable");
    board_hw_load();
    s_app = esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_OTA_0, NULL);
    if (!s_rx || !s_app) {
        ESP_LOGE(TAG, "no %s", s_app ? "memory" : "app partition");
        return;
    }
    bool ok = app_ok();
    esp_ota_img_states_t ota;
    if (esp_ota_get_state_partition(s_app, &ota) == ESP_OK) s_crashed = ota == ESP_OTA_IMG_ABORTED || ota == ESP_OTA_IMG_INVALID;
    s_st.app_ok = ok;
    rails_on();
    int mv = battery_mv(256);
    bool usb = BOARD_HAS_VBUS_SENSE && sense_vbus_present();
    bool dead = mv != SENSE_ERR && mv < BATT_DEAD_MV;
    bool low = mv != SENSE_ERR && mv < BATT_LOW_MV;
    ESP_LOGI(TAG, "update loader %s, board %s; app %s%s, battery %d mV%s", esp_app_get_description()->version,
             LOADER_DESC.board,  // (used here, or the linker leaves it out)
             ok ? "whole" : "missing or broken", s_crashed ? ", reset during its trial" : "", mv, usb ? ", USB" : "");
    ESP_LOGI(TAG, "this start's reset reason: %d", (int)esp_reset_reason());
    if (dead || (low && !usb)) {
        // Too low to update, or to wait: the app looks after a low battery. Not one that was reset during its trial:
        // that could go round and round, and flatten the cell.
        if (ok && !s_crashed) start_app();
        show("bAtt", "Lo");
        vTaskDelay(pdMS_TO_TICKS(1000));
        show("", "");
        sleep_now(dead);
    }
    show("bLE", "OtA");
    ble_start();
    s_last_ms = now_ms();
    for (;;) {
        tend();
        lock();
        uint8_t req = s_req, state = s_st.state;
        s_req = REQ_NONE;
        unlock();
        if (req == REQ_BEGIN || req == REQ_WRITE) {
            begin();
        } else if (req == REQ_READ && state != ST_RECEIVING) {
            read_out();
        } else if (req == REQ_STOP) {
            if (state == ST_STARTING || state == ST_RECEIVING) finish(ST_FAILED, E_STOPPED);
        } else if (req == REQ_START_APP) {
            if (state != ST_RECEIVING && app_ok()) start_app();
            notify();
        } else if (state == ST_RECEIVING) {
            receive();
        } else {
            uint32_t idle = now_ms() - s_last_ms;
            if (s_conn < 0 && idle > WAIT_MS) {
                leave(false);
                s_last_ms = now_ms();
            }
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(100));
        }
#if BOARD_HAS_STAT_LED
        gpio_set_level(PIN_STAT_LED, STAT_LED_LEVEL(now_ms() / (s_conn >= 0 ? 125 : 500) & 1));  // blinks: the loader
#endif
    }
}

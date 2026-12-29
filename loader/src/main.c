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
#include "driver/rtc_io.h"
#include "esp_private/periph_ctrl.h"
#include "esp_app_desc.h"
#include "esp_app_format.h"
#include "esp_image_format.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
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
#include "nvs_flash.h"
#include "sense.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"
#include "update_desc.h"

static const char *TAG = "loader";

#define WAIT_MS      (2 * 60 * 1000)   // nobody connected for this long: on to the app, or off without a good one
#define CONN_IDLE_MS (5 * 60 * 1000)   // connected, but nothing asked or sent for this long: dropped
#define DATA_IDLE_MS (20 * 1000)       // an update with no data for this long has failed
#define HOLD_MS      3000              // the lid (or BOOT) held this long: the same at once
#define BATT_MS      (10 * 1000)       // between battery readings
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
enum { OP_BEGIN = 1, OP_STOP = 2, OP_START_APP = 3 };
enum { REQ_NONE = 0, REQ_BEGIN, REQ_STOP, REQ_START_APP };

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
static bool s_asked;                   // under s_mu: this gap in the data has had its resend
static volatile uint32_t s_last_ms;    // the last data, command, connection or disconnection
static StreamBufferHandle_t s_rx;
static TaskHandle_t s_main;
static volatile int s_conn = -1;
static uint16_t s_ctl_h;
static uint8_t s_addr[6];
static uint16_t s_node;
static const esp_partition_t *s_app;
static bool s_crashed;                 // the app was reset during its trial

static uint32_t now_ms(void) { return (uint32_t)(esp_timer_get_time() / 1000); }
static void lock(void) { xSemaphoreTake(s_mu, portMAX_DELAY); }
static void unlock(void) { xSemaphoreGive(s_mu); }

// ---- BLE ---------------------------------------------------------------------------
// 5c0b00NN-7a1e-4d2b-9f3a-6b1e2d3c4f50, as the app's (src/ble.c), whose service is 01.
#define UUID(n) BLE_UUID128_INIT(0x50, 0x4f, 0x3c, 0x2d, 0x1e, 0x6b, 0x3a, 0x9f, 0x2b, 0x4d, 0x1e, 0x7a, (n), 0x00, 0x0b, 0x5c)
static const ble_uuid128_t SVC_UUID = UUID(0x20);
static const ble_uuid128_t INFO_UUID = UUID(0x21);
static const ble_uuid128_t CTL_UUID = UUID(0x22);
static const ble_uuid128_t DATA_UUID = UUID(0x23);
enum { CHR_INFO = 1, CHR_CTL, CHR_DATA };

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
        if (om && ble_gatts_notify_custom((uint16_t)conn, s_ctl_h, om) == 0) return;
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    ESP_LOGW(TAG, "a status didn't go out");
}

// What the page shows and checks: one value a line.
static int info_text(uint16_t conn, char *b, size_t max)
{
    esp_app_desc_t d;
    bool have = esp_ota_get_partition_description(s_app, &d) == ESP_OK;
    lock();
    bool ok = s_st.app_ok;
    unlock();
    int n = snprintf(b, max, "%s\n%04X\n%s\n%s\n%s\n%lu\n%u\n%d", BOARD_ENV, s_node, esp_app_get_description()->version,
                     have && ok ? d.version : "-", !ok ? "none" : s_crashed ? "crashed" : "ok", (unsigned long)s_app->size,
                     ble_att_mtu(conn), (int)esp_reset_reason());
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
    uint8_t b[8];
    uint16_t n = 0;
    if (ble_hs_mbuf_to_flat(om, b, sizeof b, &n) || n < 1) return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    uint8_t req = b[0] == OP_BEGIN && n == 5 ? REQ_BEGIN : b[0] == OP_STOP ? REQ_STOP : b[0] == OP_START_APP ? REQ_START_APP : REQ_NONE;
    if (!req) return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    s_last_ms = now_ms();
    lock();
    s_req = req;
    if (req == REQ_BEGIN) {
        s_req_size = get32(b + 1);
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
    if (ctxt->op == BLE_GATT_ACCESS_OP_WRITE_CHR) return which == CHR_DATA ? on_data(ctxt->om) : on_ctl(ctxt->om);
    if (ctxt->op != BLE_GATT_ACCESS_OP_READ_CHR) return BLE_ATT_ERR_UNLIKELY;
    static char b[160];  // (host task only)
    int n = STATUS_LEN;
    if (which == CHR_INFO) n = info_text(conn, b, sizeof b);
    else status_bytes((uint8_t *)b);
    return os_mbuf_append(ctxt->om, b, n) ? BLE_ATT_ERR_INSUFFICIENT_RES : 0;
}

static const struct ble_gatt_svc_def SVCS[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &SVC_UUID.u,
        .characteristics =
            (struct ble_gatt_chr_def[]){
                {.uuid = &INFO_UUID.u, .access_cb = chr_access, .arg = (void *)CHR_INFO, .flags = BLE_GATT_CHR_F_READ},
                {.uuid = &CTL_UUID.u, .access_cb = chr_access, .arg = (void *)CHR_CTL, .val_handle = &s_ctl_h,
                 .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_NOTIFY},
                {.uuid = &DATA_UUID.u, .access_cb = chr_access, .arg = (void *)CHR_DATA, .flags = BLE_GATT_CHR_F_WRITE_NO_RSP},
                {0},
            },
    },
    {0},
};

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
    if (!rc) rc = ble_gap_adv_start(BLE_OWN_ADDR_RANDOM, NULL, BLE_HS_FOREVER, &p, gap_event, NULL);
    if (rc && rc != BLE_HS_EALREADY) ESP_LOGE(TAG, "advertising: %d", rc);
}

static void on_sync(void)
{
    int rc = ble_hs_id_set_rnd(s_addr);
    if (rc) ESP_LOGE(TAG, "address: %d", rc);
    advertise();
}

static void host_task(void *arg)
{
    nimble_port_run();
    nimble_port_freertos_deinit();
}

static void ble_start(void)
{
    // Not the app's address: a phone remembers a device's services by its address, and would look for the app's
    // here. A static random one made from it, the last two bytes (the node id) kept. The page picks it as a new device.
    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_BT);
    for (int i = 0; i < 6; i++) s_addr[i] = mac[5 - i];
    s_addr[2] ^= 0xA5;
    s_addr[5] |= 0xC0;
    s_node = (uint16_t)(s_addr[1] << 8 | s_addr[0]);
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
    bool fits = size >= BLOCK && size <= s_app->size;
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
    if (!s_ota_open) {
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
    esp_err_t err = esp_ota_write(s_ota, s_block, s_block_n);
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
static void go_off(bool dead)
{
    if (!CAN_SLEEP) return;
    if (s_ota_open) esp_ota_abort(s_ota);
    s_ota_open = false;
    show(dead ? "bAtt" : "oFF", dead ? "Lo" : "");
    int conn = s_conn;
    if (conn >= 0) ble_gap_terminate((uint16_t)conn, BLE_ERR_REM_USER_CONN_TERM);
    vTaskDelay(pdMS_TO_TICKS(1000));
    nimble_port_stop();
    nimble_port_deinit();
    show("", "");
    sleep_now(dead);
}

// Out of the loader: into the app if there's a good one, else off. An app that was reset during its trial only when asked
// for by hand (or on a board that can't switch off), or the two could go round and round until the cell is flat.
static void leave(bool by_hand, bool dead)
{
    if (app_ok() && (by_hand || !s_crashed || !CAN_SLEEP)) start_app();
    go_off(dead);
}

// Every pass, whatever else is going on: the lid's hold and the battery.
static void tend(void)
{
    static bool seen_open;  // (a press that woke it isn't a hold)
    static uint32_t down_at, batt_at;
    static int low;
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
        leave(true, false);
        show("bLE", "OtA");  // (a board that can't switch off)
        seen_open = false;
        s_last_ms = now_ms();
    }
    if (now - batt_at < BATT_MS) return;
    batt_at = now;
    int mv = battery_mv(64);
    low = mv != SENSE_ERR && mv < BATT_DEAD_MV ? low + 1 : 0;
    if (low < 3) return;
    ESP_LOGW(TAG, "battery %d mV: dead", mv);
    leave(false, true);  // (the app looks after a dead battery itself)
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
    ESP_LOGI(TAG, "update loader %s, board " BOARD_ENV "; app %s%s, battery %d mV%s", esp_app_get_description()->version,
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
        if (req == REQ_BEGIN) {
            begin();
        } else if (req == REQ_STOP) {
            if (state == ST_STARTING || state == ST_RECEIVING) finish(ST_FAILED, E_STOPPED);
        } else if (req == REQ_START_APP) {
            if (state != ST_RECEIVING && app_ok()) start_app();
            notify();
        } else if (state == ST_RECEIVING) {
            receive();
        } else {
            uint32_t idle = now_ms() - s_last_ms;
            if (s_conn >= 0) {
                if (idle > CONN_IDLE_MS) ble_gap_terminate((uint16_t)s_conn, BLE_ERR_REM_USER_CONN_TERM);
            } else if (idle > WAIT_MS) {
                leave(false, false);
                s_last_ms = now_ms();
            }
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(100));
        }
#if BOARD_HAS_STAT_LED
        gpio_set_level(PIN_STAT_LED, STAT_LED_LEVEL(now_ms() / (s_conn >= 0 ? 125 : 500) & 1));  // blinks: the loader
#endif
    }
}

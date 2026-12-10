#include "ota.h"
#include <string.h>
#include "esp_app_desc.h"
#include "esp_app_format.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sdkconfig.h"

static const char *TAG = "ota";

// The host task copies each chunk into a block; a full block goes to the flash task, which writes it and frees it.
// The page keeps at most OTA_WINDOW (design/ota.md) bytes past `written` in flight, so with these four blocks a
// chunk only finds no room if the page sends more than that.
#define BLOCK_SIZE 4096
#define BLOCKS 4
#define IDLE_MS 30000  // no data for this long in an update: given up (the page went, or the link is stuck)

typedef struct {
    uint8_t data[BLOCK_SIZE];  // (first, so the image header and app description in block 0 are aligned)
    uint16_t len;
} block_t;

enum { M_BEGIN, M_BLOCK, M_END, M_ABORT };
typedef struct {
    uint8_t kind;
    uint8_t idx;
} msg_t;

static block_t *s_blk;  // BLOCKS of them, allocated at the first update and kept
static QueueHandle_t s_work, s_free;
static SemaphoreHandle_t s_mu;
static ota_status_t s_st;      // under s_mu
static int s_fill = -1;        // the block being filled (host task, under s_mu)
static bool s_resend_told;     // a resend asked for and not yet answered (under s_mu)
static int64_t s_last_us;      // the last data or begin (under s_mu)
static void (*s_notify)(void);
static esp_ota_handle_t s_h;   // flash task only
static const esp_partition_t *s_part;
static volatile bool s_restart, s_trial;

static void notify(void)
{
    if (s_notify) s_notify();
}

static void set_state(uint8_t state, uint8_t err)
{
    xSemaphoreTake(s_mu, portMAX_DELAY);
    s_st.state = state;
    s_st.err = err;
    xSemaphoreGive(s_mu);
    notify();
}

static void fail(uint8_t err, const char *what, esp_err_t e)
{
    ESP_LOGW(TAG, "update failed: %s (%s)", what, esp_err_to_name(e));
    if (s_h) esp_ota_abort(s_h);
    s_h = 0;
    set_state(OTA_FAILED, err);
}

// Block 0: an app image for this chip, and this firmware's (the same project name), not some other .bin.
static bool image_ok(const block_t *b)
{
    const size_t at = sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t);
    if (b->len < at + sizeof(esp_app_desc_t)) return false;
    const esp_image_header_t *h = (const esp_image_header_t *)b->data;
    if (h->magic != ESP_IMAGE_HEADER_MAGIC || h->chip_id != CONFIG_IDF_FIRMWARE_CHIP_ID) return false;
    const esp_app_desc_t *d = (const esp_app_desc_t *)(b->data + at);
    if (d->magic_word != ESP_APP_DESC_MAGIC_WORD) return false;
    ESP_LOGI(TAG, "image: %.32s %.32s, built %.16s %.16s", d->project_name, d->version, d->date, d->time);
    return strncmp(d->project_name, esp_app_get_description()->project_name, sizeof d->project_name) == 0;
}

static void flash_task(void *arg)
{
    for (;;) {
        msg_t m;
        if (xQueueReceive(s_work, &m, pdMS_TO_TICKS(1000)) != pdTRUE) {
            xSemaphoreTake(s_mu, portMAX_DELAY);
            bool idle = s_st.state == OTA_RECEIVING && esp_timer_get_time() - s_last_us > IDLE_MS * 1000LL;
            xSemaphoreGive(s_mu);
            if (idle) fail(OTA_E_TIMEOUT, "no data", ESP_ERR_TIMEOUT);
            continue;
        }
        uint8_t state = s_st.state;  // (only this task changes it from here on, apart from begin)
        switch (m.kind) {
        case M_BEGIN: {
            if (s_h) esp_ota_abort(s_h);
            s_h = 0;
            xQueueReset(s_free);
            for (uint8_t i = 0; i < BLOCKS; i++) xQueueSend(s_free, &i, 0);
            s_part = esp_ota_get_next_update_partition(NULL);
            // Sequential writes: each sector is erased as the writes reach it, not the whole slot first.
            esp_err_t e = s_part ? esp_ota_begin(s_part, OTA_WITH_SEQUENTIAL_WRITES, &s_h) : ESP_ERR_NOT_FOUND;
            if (e != ESP_OK) {
                s_h = 0;
                fail(e == ESP_ERR_OTA_ROLLBACK_INVALID_STATE ? OTA_E_TRIAL : OTA_E_FLASH, "begin", e);
                break;
            }
            ESP_LOGI(TAG, "update: %lu bytes into %s (0x%lx)", (unsigned long)s_st.size, s_part->label,
                     (unsigned long)s_part->address);
            xSemaphoreTake(s_mu, portMAX_DELAY);
            s_st.next = s_st.written = 0;
            s_fill = -1;
            s_resend_told = false;
            s_last_us = esp_timer_get_time();
            xSemaphoreGive(s_mu);
            set_state(OTA_RECEIVING, OTA_OK);
            break;
        }
        case M_BLOCK: {
            const block_t *b = &s_blk[m.idx];
            if ((state == OTA_RECEIVING || state == OTA_FINISHING) && s_h) {
                esp_err_t e = ESP_OK;
                if (s_st.written == 0 && !image_ok(b)) {
                    fail(OTA_E_NOT_BUTTON, "not this firmware's image", ESP_ERR_INVALID_ARG);
                } else if ((e = esp_ota_write(s_h, b->data, b->len)) != ESP_OK) {
                    fail(OTA_E_FLASH, "write", e);
                } else {
                    xSemaphoreTake(s_mu, portMAX_DELAY);
                    s_st.written += b->len;
                    xSemaphoreGive(s_mu);
                    notify();
                }
            }
            xQueueSend(s_free, &m.idx, 0);
            break;
        }
        case M_END: {
            if (state != OTA_FINISHING || !s_h) break;
            esp_err_t e = esp_ota_end(s_h);  // checks the whole image (format, appended SHA-256)
            s_h = 0;
            if (e != ESP_OK) {
                fail(e == ESP_ERR_OTA_VALIDATE_FAILED ? OTA_E_VERIFY : OTA_E_FLASH, "end", e);
                break;
            }
            e = esp_ota_set_boot_partition(s_part);
            if (e != ESP_OK) {
                fail(OTA_E_FLASH, "boot partition", e);
                break;
            }
            ESP_LOGW(TAG, "update done: %s boots next (on trial until the page keeps it); restarting", s_part->label);
            set_state(OTA_DONE, OTA_OK);
            vTaskDelay(pdMS_TO_TICKS(500));  // (the status notification goes out first)
            s_restart = true;
            break;
        }
        case M_ABORT:
            if (s_h) esp_ota_abort(s_h);
            s_h = 0;
            if (state == OTA_STARTING || state == OTA_RECEIVING || state == OTA_FINISHING)
                fail(OTA_E_ABORTED, "stopped (by the page, or its link went)", ESP_OK);
            break;
        }
    }
}

void ota_init(void (*fn)(void))
{
    s_notify = fn;
    s_mu = xSemaphoreCreateMutex();
    s_work = xQueueCreate(BLOCKS + 4, sizeof(msg_t));
    s_free = xQueueCreate(BLOCKS, sizeof(uint8_t));
    xTaskCreate(flash_task, "ota", 6144, NULL, 3, NULL);
    const esp_partition_t *run = esp_ota_get_running_partition();
    esp_ota_img_states_t st;
    s_trial = run && esp_ota_get_state_partition(run, &st) == ESP_OK && st == ESP_OTA_IMG_PENDING_VERIFY;
    ESP_LOGI(TAG, "running from %s%s", run ? run->label : "?",
             s_trial ? ": ON TRIAL (a reset before the page keeps it goes back to the other slot)" : "");
}

static void post(uint8_t kind, uint8_t idx)
{
    msg_t m = {.kind = kind, .idx = idx};
    xQueueSend(s_work, &m, portMAX_DELAY);  // (room for every block and the control messages)
}

int ota_begin(uint32_t size)
{
    if (!s_mu) return OTA_E_FLASH;
    const esp_partition_t *p = esp_ota_get_next_update_partition(NULL);
    if (!size || !p || size > p->size) return OTA_E_SIZE;
    if (!s_blk) s_blk = heap_caps_malloc(sizeof(block_t) * BLOCKS, MALLOC_CAP_8BIT);
    if (!s_blk) return OTA_E_FLASH;
    xSemaphoreTake(s_mu, portMAX_DELAY);
    bool busy = s_st.state == OTA_STARTING || s_st.state == OTA_RECEIVING || s_st.state == OTA_FINISHING ||
                s_st.state == OTA_DONE;
    if (!busy) {
        s_st = (ota_status_t){.state = OTA_STARTING, .size = size};
        s_fill = -1;
        s_last_us = esp_timer_get_time();
    }
    xSemaphoreGive(s_mu);
    if (busy) return OTA_E_BUSY;
    post(M_BEGIN, 0);
    return OTA_OK;
}

int ota_data(uint32_t off, const uint8_t *p, size_t n)
{
    int rc = OTA_OK;
    bool tell = false;
    xSemaphoreTake(s_mu, portMAX_DELAY);
    if (s_st.state != OTA_RECEIVING) {
        rc = OTA_E_ABORTED;
    } else if (off != s_st.next || !n || n > BLOCK_SIZE || off + n > s_st.size) {
        rc = OTA_E_RESEND;  // (a chunk lost before this one, or a resend's stragglers: dropped)
    } else {
        if (s_fill < 0) {
            uint8_t i;
            if (xQueueReceive(s_free, &i, 0) == pdTRUE) {
                s_fill = i;
                s_blk[i].len = 0;
            }
        }
        if (s_fill < 0) {
            rc = OTA_E_RESEND;  // no room: the page is past its window
        } else {
            block_t *b = &s_blk[s_fill];
            memcpy(b->data + b->len, p, n);
            b->len += n;
            s_st.next += n;
            s_resend_told = false;
            s_last_us = esp_timer_get_time();
            // Full (another chunk this size won't fit), or the last: to the flash task.
            if (BLOCK_SIZE - b->len < n || s_st.next == s_st.size) {
                post(M_BLOCK, (uint8_t)s_fill);
                s_fill = -1;
            }
        }
    }
    if (rc == OTA_E_RESEND && !s_resend_told) {
        s_resend_told = true;  // once per gap: the chunks already on their way after it are dropped quietly
        s_st.err = OTA_E_RESEND;
        tell = true;
    } else if (rc == OTA_OK && s_st.err == OTA_E_RESEND) {
        s_st.err = OTA_OK;
    }
    xSemaphoreGive(s_mu);
    if (tell) notify();
    return rc;
}

int ota_end(void)
{
    xSemaphoreTake(s_mu, portMAX_DELAY);
    int rc = s_st.state != OTA_RECEIVING ? OTA_E_ABORTED : s_st.next != s_st.size ? OTA_E_SHORT : OTA_OK;
    if (rc == OTA_OK) s_st.state = OTA_FINISHING;
    xSemaphoreGive(s_mu);
    if (rc == OTA_OK) {
        post(M_END, 0);  // (after the last block, already queued)
    } else if (rc == OTA_E_SHORT) {
        ESP_LOGW(TAG, "update failed: end with %lu of %lu bytes", (unsigned long)s_st.next, (unsigned long)s_st.size);
        set_state(OTA_FAILED, OTA_E_SHORT);
        post(M_ABORT, 0);  // (closes the slot's handle)
    }
    return rc;
}

void ota_abort(void)
{
    if (!s_mu) return;
    if (ota_active()) post(M_ABORT, 0);
}

void ota_status(ota_status_t *s)
{
    xSemaphoreTake(s_mu, portMAX_DELAY);
    *s = s_st;
    xSemaphoreGive(s_mu);
}

bool ota_active(void)
{
    uint8_t st = s_st.state;
    return st == OTA_STARTING || st == OTA_RECEIVING || st == OTA_FINISHING;
}

bool ota_restart_due(void) { return s_restart; }

bool ota_trial(void) { return s_trial; }

bool ota_confirm(void)
{
    if (!s_trial) return true;
    esp_err_t e = esp_ota_mark_app_valid_cancel_rollback();
    if (e != ESP_OK) {
        ESP_LOGW(TAG, "keep: %s", esp_err_to_name(e));
        return false;
    }
    s_trial = false;
    ESP_LOGW(TAG, "this image is kept (no longer on trial)");
    return true;
}

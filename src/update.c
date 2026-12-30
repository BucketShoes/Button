#include "update.h"
#include <string.h>
#include "ble.h"
#include "board.h"
#include "esp_app_desc.h"
#include "esp_image_format.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_timer.h"
#include "update_desc.h"

static const char *TAG = "update";

#define UPDATE_TRIAL_MS 10000

const __attribute__((section(".rodata_custom_desc"), used)) update_desc_t UPDATE_DESC = {
    .magic = UPDATE_DESC_MAGIC,
    .board = BOARD_ENV,
};

const char *update_board(void) { return UPDATE_DESC.board; }

static const esp_partition_t *loader(void)
{
    return esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_APP_FACTORY, NULL);
}

static char s_ver[sizeof((esp_app_desc_t *)0)->version];  // (read once; "": again)
static int8_t s_same = -1;

const char *update_loader_version(void)
{
    char *ver = s_ver;
    if (!ver[0]) {
        esp_app_desc_t d;
        const esp_partition_t *p = loader();
        uint8_t magic = 0;  // (written last: without it, one was cut off while it was being written)
        bool ok = p && esp_partition_read(p, 0, &magic, 1) == ESP_OK && magic == ESP_IMAGE_HEADER_MAGIC && esp_ota_get_partition_description(p, &d) == ESP_OK && !strcmp(d.project_name, "button_loader");
        strlcpy(ver, ok ? d.version : "-", sizeof s_ver);
    }
    return ver;
}

bool update_loader_same_address(void)
{
    if (s_same < 0) {  // (read once, as the version)
        update_desc_t u;
        const esp_partition_t *p = loader();
        s_same = p && strcmp(update_loader_version(), "-") && esp_partition_read(p, UPDATE_DESC_OFFSET, &u, sizeof u) == ESP_OK &&
               !memcmp(u.magic, LOADER_DESC_MAGIC, sizeof u.magic);
    }
    return s_same;
}

bool update_boot_loader(void)
{
    if (!strcmp(update_loader_version(), "-")) {
        ESP_LOGW(TAG, "no update loader on this board: it needs a USB flash first");
        return false;
    }
    esp_err_t err = esp_ota_set_boot_partition(loader());  // (checks the loader's image, then blanks otadata)
    if (err != ESP_OK) ESP_LOGE(TAG, "the loader can't be started: %s", esp_err_to_name(err));
    return err == ESP_OK;
}

// Read once: a start that isn't a trial (nearly all) costs nothing after that.
static bool s_known, s_trial;

bool update_on_trial(void)
{
    if (!s_known) {
        s_known = true;
        esp_ota_img_states_t st;
        s_trial = esp_ota_get_state_partition(esp_ota_get_running_partition(), &st) == ESP_OK && st == ESP_OTA_IMG_PENDING_VERIFY;
        if (s_trial) ESP_LOGW(TAG, "on trial: a reset within %d s of the radio's start goes back to the update loader", UPDATE_TRIAL_MS / 1000);
    }
    return s_trial;
}

void update_keep(void)
{
    if (!update_on_trial()) return;
    s_trial = false;
    esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
    ESP_LOGW(TAG, "kept: the trial is over%s%s", err == ESP_OK ? "" : ": ", err == ESP_OK ? "" : esp_err_to_name(err));
}

// ---- the loader, written by the app ---------------------------------------------------
// Nothing starts from the loader's partition meanwhile: otadata names the app, which is kept (never while it's on trial,
// when a reset would go to the loader). The image's first byte is written last, so one that was cut off never looks like
// a loader. The states and errors are the loader's own (loader/src/main.c), so the page writes either the same way.
enum { ST_IDLE = 0, ST_STARTING, ST_RECEIVING, ST_CHECKING, ST_DONE, ST_FAILED };
enum { E_OK = 0, E_NOT_IMAGE = 1, E_BOARD = 3, E_SIZE = 4, E_FLASH = 5, E_VERIFY = 6, E_STOPPED = 7, E_TIMEOUT = 8, E_TRIAL = 9 };
#define SECTOR 4096
#define TELL_EVERY 1024      // the page is told how far it is this often: it sends at most 4 KB past it (docs/update.js)
#define LDR_IDLE_MS 20000
static struct {
    volatile uint8_t state;
    uint8_t err, resend;
    bool asked;              // this gap has had its resend
    uint32_t size, next, erased, told;
    size_t left;             // of the chunk that's coming
    volatile uint32_t at;    // ms, its last data
} s_l;

static uint32_t ms(void) { return (uint32_t)(esp_timer_get_time() / 1000); }

static void ldr_end(uint8_t state, uint8_t err)
{
    s_l.err = err;
    s_l.left = 0;
    s_l.state = state;
    s_ver[0] = 0;
    s_same = -1;
    if (err) ESP_LOGW(TAG, "writing the loader failed: %d, at %lu of %lu", err, (unsigned long)s_l.next, (unsigned long)s_l.size);
    else if (state == ST_DONE) ESP_LOGW(TAG, "the loader is written: %s", update_loader_version());
}

uint32_t update_ldr_room(void)
{
    const esp_partition_t *p = loader();
    return p ? p->size : 0;
}
bool update_ldr_busy(void) { return s_l.state == ST_RECEIVING || s_l.state == ST_CHECKING; }
bool update_ldr_checking(void) { return s_l.state == ST_CHECKING; }
void update_ldr_gone(void)
{
    if (s_l.state == ST_RECEIVING) ldr_end(ST_FAILED, E_STOPPED);
}

bool update_ldr_ctl(const uint8_t *b, size_t n)
{
    if (b[0] == 2) {
        update_ldr_gone();
        return true;
    }
    if (b[0] != 1 || n != UPDATE_LDR_BEGIN_LEN) return false;
    if (s_l.state == ST_CHECKING) return true;  // (its answer is coming)
    const esp_partition_t *p = loader();
    update_desc_t d;
    memcpy(&d, b + 5, sizeof d);
    s_l.size = b[1] | b[2] << 8 | b[3] << 16 | (uint32_t)b[4] << 24;
    s_l.next = s_l.told = 0;
    s_l.asked = false;
    uint8_t bad = update_on_trial() ? E_TRIAL
                  : memcmp(d.magic, LOADER_DESC_MAGIC, sizeof d.magic) ? E_NOT_IMAGE
                  : strncmp(d.board, BOARD_ENV, sizeof d.board) ? E_BOARD
                  : !p || s_l.size < SECTOR || s_l.size > p->size ? E_SIZE : E_OK;
    if (bad) {
        ldr_end(ST_FAILED, bad);
        return true;
    }
    // From here there's no loader until this one is whole.
    if (esp_partition_erase_range(p, 0, SECTOR) != ESP_OK) {
        ldr_end(ST_FAILED, E_FLASH);
        return true;
    }
    s_l.erased = SECTOR;
    s_l.at = ms();
    ldr_end(ST_RECEIVING, E_OK);
    ESP_LOGW(TAG, "writing the loader: %lu bytes", (unsigned long)s_l.size);
    return true;
}

bool update_ldr_data_at(uint32_t off, size_t n)
{
    s_l.left = 0;
    if (s_l.state != ST_RECEIVING) return false;
    s_l.at = ms();
    if (off == s_l.next && off + n <= s_l.size) {
        s_l.left = n;
        s_l.asked = false;
        return false;
    }
    if (s_l.asked) return false;  // (chunks already on their way after the gap: asked once)
    s_l.asked = true;
    s_l.resend++;
    return true;
}

bool update_ldr_data(const uint8_t *b, size_t n)
{
    if (s_l.state != ST_RECEIVING || !s_l.left) return false;
    if (n > s_l.left) n = s_l.left;
    const esp_partition_t *p = loader();
    esp_err_t err = ESP_OK;
    if (s_l.next == 0 && b[0] != ESP_IMAGE_HEADER_MAGIC) {
        ldr_end(ST_FAILED, E_NOT_IMAGE);
        return true;
    }
    while (err == ESP_OK && s_l.next + n > s_l.erased) {
        err = esp_partition_erase_range(p, s_l.erased, SECTOR);
        s_l.erased += SECTOR;
    }
    size_t skip = s_l.next == 0;  // (the first byte: last, in update_tick)
    if (err == ESP_OK && n > skip) err = esp_partition_write(p, s_l.next + skip, b + skip, n - skip);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "the loader at %lu: %s", (unsigned long)s_l.next, esp_err_to_name(err));
        ldr_end(ST_FAILED, E_FLASH);
        return true;
    }
    s_l.next += n;
    s_l.left -= n;
    if (s_l.next == s_l.size) s_l.state = ST_CHECKING;
    else if (s_l.next - s_l.told < TELL_EVERY) return false;
    s_l.told = s_l.next;
    return true;
}

void update_ldr_status(uint8_t b[UPDATE_STATUS_LEN])
{
    uint32_t v[3] = {s_l.size, s_l.next, s_l.next};
    b[0] = s_l.state;
    b[1] = s_l.err;
    b[2] = s_l.resend;
    b[3] = !update_ldr_busy() && strcmp(update_loader_version(), "-");
    for (int i = 0; i < 3; i++)
        for (int k = 0; k < 4; k++) b[4 + 4 * i + k] = (uint8_t)(v[i] >> 8 * k);
}

static void ldr_tick(void)
{
    if (s_l.state == ST_RECEIVING && ms() - s_l.at > LDR_IDLE_MS) {
        ldr_end(ST_FAILED, E_TIMEOUT);
        ble_ldr_done();
    }
    if (s_l.state != ST_CHECKING) return;
    const esp_partition_t *p = loader();
    const uint8_t magic = ESP_IMAGE_HEADER_MAGIC;
    const esp_partition_pos_t pos = {.offset = p->address, .size = p->size};
    esp_image_metadata_t m;
    bool ok = esp_partition_write(p, 0, &magic, 1) == ESP_OK && esp_image_verify(ESP_IMAGE_VERIFY_SILENT, &pos, &m) == ESP_OK;
    if (!ok) esp_partition_erase_range(p, 0, SECTOR);
    ldr_end(ok ? ST_DONE : ST_FAILED, ok ? E_OK : E_VERIFY);
    ble_ldr_done();
}

void update_tick(uint32_t now, bool radio)
{
    ldr_tick();
    static uint32_t since;
    if (!update_on_trial()) return;
    if (!radio) since = 0;
    else if (!since) since = now | 1;
    else if (now - since >= UPDATE_TRIAL_MS) update_keep();
}

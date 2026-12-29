#include "update.h"
#include <string.h>
#include "board.h"
#include "esp_app_desc.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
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

const char *update_loader_version(void)
{
    static char ver[sizeof((esp_app_desc_t *)0)->version];  // (read once: the loader only changes over USB)
    if (!ver[0]) {
        esp_app_desc_t d;
        const esp_partition_t *p = loader();
        bool ok = p && esp_ota_get_partition_description(p, &d) == ESP_OK && !strcmp(d.project_name, "button_loader");
        strlcpy(ver, ok ? d.version : "-", sizeof ver);
    }
    return ver;
}

bool update_loader_same_address(void)
{
    static int8_t same = -1;  // (read once, as the version)
    if (same < 0) {
        update_desc_t u;
        const esp_partition_t *p = loader();
        same = p && strcmp(update_loader_version(), "-") && esp_partition_read(p, UPDATE_DESC_OFFSET, &u, sizeof u) == ESP_OK &&
               !memcmp(u.magic, LOADER_DESC_MAGIC, sizeof u.magic);
    }
    return same;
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

void update_tick(uint32_t now, bool radio)
{
    static uint32_t since;
    if (!update_on_trial()) return;
    if (!radio) since = 0;
    else if (!since) since = now | 1;
    else if (now - since >= UPDATE_TRIAL_MS) update_keep();
}

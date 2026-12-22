#include "config.h"
#include <math.h>
#include <string.h>
#include "esp_app_desc.h"
#include "esp_log.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "config";

// Versions 2 to 4 as saved: a byte per flag, the debug byte, and the idle times in a byte each (version 2
// stopped before them).
typedef struct __attribute__((packed)) {
    uint8_t version, mode, sound_set, count_up, show_numbers, initial_owner, default_capture, volume;
    uint16_t hold_ms;
    uint8_t led_level, debug;
    uint32_t duration_ms[2];
    uint8_t colour[2][3];
    char name[16];
    uint8_t idle_min[4];
} config_v4_t;
_Static_assert(sizeof(config_v4_t) == 46, "version 4 was 46 bytes");
#define CONFIG_V2_LEN 42  // version 2 was version 4 without the idle times

static void config_from_v4(config_t *c, const config_v4_t *o, bool idle)
{
    c->mode = o->mode;
    c->sound_set = o->sound_set;
    c->count_up = o->count_up != 0;
    c->show_numbers = o->show_numbers != 0;
    c->initial_owner = o->initial_owner > 2 ? 0 : o->initial_owner;
    c->default_capture = o->default_capture > 2 ? 0 : o->default_capture;
    c->awake_led = o->debug & 1;
    c->volume = o->volume;
    c->hold_ms = o->hold_ms;
    c->led_level = o->led_level;
    memcpy(c->duration_ms, o->duration_ms, sizeof c->duration_ms);
    memcpy(c->colour, o->colour, sizeof c->colour);
    memcpy(c->name, o->name, sizeof c->name);
    if (idle) {  // (otherwise they keep their defaults)
        c->sparse_min = o->idle_min[0];
        c->dim_min = o->idle_min[1];
        c->auto_off_min = o->idle_min[2];
        c->switch_off_min = o->idle_min[3];
    }
}

void config_defaults(config_t *c)
{
    memset(c, 0, sizeof *c);
    c->version = CONFIG_VERSION;
    c->mode = MODE_TWO_TIMERS;
    c->count_up = 0;
    c->show_numbers = 1;
    c->initial_owner = 0;
    c->default_capture = 0;  // random
    // Full volume (100 %, 0 dB) and full LED brightness (from 2026-12-05). A brown-out reset starts both capped
    // until changed (main.c, BROWNOUT_CAP_*: half amplitude, 50 % LED duty): on USB power with no cell, the 400 mA
    // charger feeds VSYS and a loud sound can brown it out.
    c->volume = 100;
    c->led_level = 255;
    c->hold_ms = 3000;
    c->duration_ms[0] = c->duration_ms[1] = 10 * 60 * 1000;
    // Team 1 purple, team 2 yellow. The numbers don't look like that on a screen (they look pink and
    // orange), because they're tuned for these LEDs, whose green is far brighter than the red and
    // whose blue is cyan-ish: 255/255/0 shows plainly green and 0/255/255 nearly white. They're screen
    // values (the LEDs decode them, see team_colour in main.c), the same LED mix as the 255/0/128 and
    // 255/127/0 that were tuned by eye before that.
    static const uint8_t COL[2][3] = {{255, 0, 255}, {255, 186, 0}};  // purple, yellow (on the LEDs)
    memcpy(c->colour, COL, sizeof COL);
    c->sound_set = SOUNDS_MEDIEVAL;
    c->sparse_min = 11;
    c->dim_min = 31;
    c->auto_off_min = 61;
    c->switch_off_min = 121;
    c->scan_flags = CONFIG_SCAN | CONFIG_REPORT | CONFIG_FTM | CONFIG_SLEEP_ON | CONFIG_PWR_HOLD;  // (light sleep allowed: the default from 2026-12-18)
    c->report_ds = 10;
    c->wifi_tx_qdbm = CONFIG_TX_DEFAULT;
    c->ftm_dir = 0;  // auto
    c->scan_spans = 1;  // (as the fast tests: a session to each node about every 2 s with up to 8 nodes)
    c->coded_every = 0;  // auto
    c->span_ms = 1000;
}

void config_sanitise(config_t *c)
{
    c->version = CONFIG_VERSION;
    if (c->mode > MODE_DISTANCE) c->mode = MODE_TWO_TIMERS;
    if (c->ftm_dir > 2) c->ftm_dir = 0;
    if (c->scan_spans < 1) c->scan_spans = 1;
    if (c->scan_spans > CONFIG_SPANS_MAX) c->scan_spans = CONFIG_SPANS_MAX;
    if (c->span_ms < CONFIG_SPAN_MIN) c->span_ms = c->span_ms ? CONFIG_SPAN_MIN : 1000;
    if (c->span_ms > CONFIG_SPAN_MAX) c->span_ms = CONFIG_SPAN_MAX;
    if (c->sound_set >= SOUNDS_COUNT) c->sound_set = SOUNDS_SCIFI;
    if (c->volume > CONFIG_VOLUME_MAX) c->volume = CONFIG_VOLUME_MAX;
    if (c->initial_owner > 2) c->initial_owner = 0;
    if (c->default_capture > 2) c->default_capture = 0;
    c->scan_flags &= CONFIG_SCAN | CONFIG_REPORT | CONFIG_FTM | CONFIG_SLEEP_ON | CONFIG_PWR_HOLD;
    c->spare = 0;
    if (c->report_ds < 1) c->report_ds = 10;
    if (c->report_ds > 100) c->report_ds = 100;
    {  // (down to IDF's step at or below it, as IDF itself would; below the lowest: the lowest)
        static const uint8_t STEPS[] = CONFIG_TX_STEPS;
        uint8_t q = STEPS[0];
        for (size_t i = 0; i < sizeof STEPS; i++)
            if (STEPS[i] <= c->wifi_tx_qdbm) q = STEPS[i];
        c->wifi_tx_qdbm = q;
    }
#define IDLE_CLAMP(f)     if (c->f > CONFIG_IDLE_MAX_MIN) c->f = CONFIG_IDLE_MAX_MIN
    IDLE_CLAMP(sparse_min);
    IDLE_CLAMP(dim_min);
    IDLE_CLAMP(auto_off_min);
    IDLE_CLAMP(switch_off_min);
#undef IDLE_CLAMP
    if (c->hold_ms < 500) c->hold_ms = 500;
    if (c->hold_ms > 60000) c->hold_ms = 60000;
    for (int t = 0; t < 2; t++) {
        if (c->duration_ms[t] > 24u * 3600 * 1000) c->duration_ms[t] = 24u * 3600 * 1000;
        if (!c->count_up && c->duration_ms[t] < 1000) c->duration_ms[t] = 1000;  // 0 only means "no limit" counting up
    }
    c->name[sizeof c->name - 1] = 0;
}

void config_load(config_t *c)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        err = nvs_flash_init();
    }
    config_defaults(c);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "nvs init failed: %s", esp_err_to_name(err));
        return;
    }
    nvs_handle_t h;
    if (nvs_open("button", NVS_READONLY, &h) != ESP_OK) {
        ESP_LOGI(TAG, "no saved settings, using defaults");
        return;
    }
    union {
        config_t now;
        config_v4_t v4;
    } tmp;
    size_t len = sizeof tmp;
    esp_err_t got = nvs_get_blob(h, "cfg", &tmp, &len);
    uint8_t ver = got == ESP_OK && len ? tmp.now.version : 0;
    if (ver == CONFIG_VERSION && len == sizeof(config_t)) {
        *c = tmp.now;
        config_sanitise(c);
        ESP_LOGI(TAG, "loaded saved settings");
    } else if (ver == 9 && len == CONFIG_V9_LEN) {
        memcpy(c, &tmp.now, CONFIG_V9_LEN);  // version 10 added the span length: version 9's were 1000 ms
        config_sanitise(c);
        ESP_LOGI(TAG, "loaded saved settings (version 9, spans of 1000 ms)");
    } else if (ver == 8 && len == CONFIG_V8_LEN) {
        memcpy(c, &tmp.now, CONFIG_V8_LEN);  // version 9 added the radio schedule at the end: defaults, never changed
        config_sanitise(c);
        ESP_LOGI(TAG, "loaded saved settings (version 8, radio schedule defaulted)");
    } else if (ver == 7 && len == CONFIG_V7_LEN) {
        memcpy(c, &tmp.now, CONFIG_V7_LEN);  // version 8 added the Wi-Fi power at the end: its default
        config_sanitise(c);
        ESP_LOGI(TAG, "loaded saved settings (version 7, Wi-Fi power defaulted)");
    } else if (ver == 6 && len == CONFIG_V6_LEN) {
        memcpy(c, &tmp.now, CONFIG_V6_LEN);  // version 7 added the FTM offset at the end: 0 until calibrated
        config_sanitise(c);
        ESP_LOGI(TAG, "loaded saved settings (version 6, no FTM offset yet)");
    } else if (ver == 5 && len == CONFIG_V5_LEN) {
        memcpy(c, &tmp.now, CONFIG_V5_LEN);  // version 6 added the scan settings at the end: they keep their defaults
        config_sanitise(c);
        ESP_LOGI(TAG, "loaded saved settings (version 5, scan settings defaulted)");
    } else if ((ver == 3 || ver == 4) && len == sizeof(config_v4_t)) {
        config_from_v4(c, &tmp.v4, true);
        if (ver == 3) c->volume = (uint8_t)((c->volume * 100 + 127) / 255);  // 0..255 -> percent, the same loudness
        config_sanitise(c);
        ESP_LOGI(TAG, "loaded saved settings (version %u)", ver);
    } else if (ver == 2 && len == CONFIG_V2_LEN) {
        config_from_v4(c, &tmp.v4, false);  // the idle times keep their defaults
        c->volume = (uint8_t)((c->volume * 100 + 127) / 255);
        // Version 2 colours were sent to the LEDs as they were; now they are decoded as screen
        // colours first. Encoded here, so the LEDs look the same as before.
        for (int t = 0; t < 2; t++)
            for (int i = 0; i < 3; i++) c->colour[t][i] = (uint8_t)(255.0f * powf(c->colour[t][i] / 255.0f, 1 / 2.2f) + 0.5f);
        config_sanitise(c);
        ESP_LOGI(TAG, "loaded saved settings (version 2, idle times defaulted)");
    } else {
        ESP_LOGI(TAG, "saved settings missing or old, using defaults");
    }
    nvs_close(h);
}

void config_save(const config_t *c)
{
    nvs_handle_t h;
    if (nvs_open("button", NVS_READWRITE, &h) != ESP_OK) return;
    if (nvs_set_blob(h, "cfg", c, sizeof *c) != ESP_OK || nvs_commit(h) != ESP_OK) ESP_LOGW(TAG, "save failed");
    nvs_close(h);
}

uint8_t config_load_power(void)
{
    uint8_t p = 0;
    nvs_handle_t h;
    if (nvs_open("button", NVS_READONLY, &h) != ESP_OK) return 0;
    if (nvs_get_u8(h, "pwr", &p) != ESP_OK || p > 2) p = 0;
    nvs_close(h);
    return p;
}

void config_save_power(uint8_t p)
{
    nvs_handle_t h;
    if (nvs_open("button", NVS_READWRITE, &h) != ESP_OK) return;
    if (nvs_set_u8(h, "pwr", p) != ESP_OK || nvs_commit(h) != ESP_OK) ESP_LOGW(TAG, "power state save failed");
    nvs_close(h);
}

bool config_firmware_changed(void)
{
    const esp_app_desc_t *d = esp_app_get_description();
    uint8_t old[8] = {0};
    size_t len = sizeof old;
    nvs_handle_t h;
    if (nvs_open("button", NVS_READWRITE, &h) != ESP_OK) return false;
    bool changed = nvs_get_blob(h, "fw", old, &len) != ESP_OK || len != sizeof old ||
                   memcmp(old, d->app_elf_sha256, sizeof old) != 0;
    if (changed && (nvs_set_blob(h, "fw", d->app_elf_sha256, sizeof old) != ESP_OK || nvs_commit(h) != ESP_OK))
        ESP_LOGW(TAG, "firmware hash save failed");
    nvs_close(h);
    return changed;
}

bool config_blob_load(const char *key, void *p, size_t n)
{
    nvs_handle_t h;
    if (nvs_open("button", NVS_READONLY, &h) != ESP_OK) return false;
    size_t len = n;
    bool ok = nvs_get_blob(h, key, p, &len) == ESP_OK && len == n;
    nvs_close(h);
    return ok;
}

void config_blob_save(const char *key, const void *p, size_t n)
{
    nvs_handle_t h;
    if (nvs_open("button", NVS_READWRITE, &h) != ESP_OK) return;
    // (Reading first: an unchanged value isn't written again, which saves flash wear on repeated sleeps.)
    uint8_t old[64];
    size_t len = sizeof old;
    if (n <= sizeof old && nvs_get_blob(h, key, old, &len) == ESP_OK && len == n && memcmp(old, p, n) == 0) {
        nvs_close(h);
        return;
    }
    if (nvs_set_blob(h, key, p, n) != ESP_OK || nvs_commit(h) != ESP_OK) ESP_LOGW(TAG, "%s save failed", key);
    nvs_close(h);
}

void config_blob_erase(const char *key)
{
    nvs_handle_t h;
    if (nvs_open("button", NVS_READWRITE, &h) != ESP_OK) return;
    if (nvs_erase_key(h, key) == ESP_OK) nvs_commit(h);
    nvs_close(h);
}

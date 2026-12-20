#include "board.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_log.h"
#include "nvs.h"

static const char *TAG = "board";

// The unit's hardware record: what's fitted to this one board (an antenna on the U.FL, a GPS), which the build
// can't know. In NVS namespace "hw", apart from the settings: set only by a serial command on this unit's USB
// (board_hw_cmd), never by the page, a copy of settings, Defaults or a flash. Without one, nothing is fitted
// (the XIAO uses its ceramic antenna: never the U.FL with nothing on it).
// Fields (version 1), each kept to this meaning: u8 version, u8 antenna (HW_ANT_*), u8 GPS NMEA input GPIO
// (HW_NONE: no GPS), u8 reserved (0).
static board_hw_t s_hw = {.version = 1, .antenna = HW_ANT_BOARD, .gps_rx = HW_NONE};

const board_hw_t *board_hw(void) { return &s_hw; }

static void antenna_apply(void)
{
#if CONFIG_BOARD_XIAO_C6
    gpio_set_level(PIN_RF_ANT_SEL, s_hw.antenna == HW_ANT_EXT ? 1 : 0);
#endif
}

void board_init(void)
{
#if CONFIG_BOARD_XIAO_C6
    // RF switch: powered (GPIO3 low), the ceramic antenna (GPIO14 low) until the hardware record says otherwise
    // (board_hw_load, before the radio starts). Kept driven through auto light sleep, which otherwise floats every
    // pin (CONFIG_PM_SLP_DISABLE_GPIO).
    gpio_config_t io = {.pin_bit_mask = (1ULL << PIN_RF_SW_PWR) | (1ULL << PIN_RF_ANT_SEL), .mode = GPIO_MODE_OUTPUT};
    gpio_config(&io);
    gpio_set_level(PIN_RF_SW_PWR, 0);
    gpio_set_level(PIN_RF_ANT_SEL, 0);
    gpio_sleep_sel_dis(PIN_RF_SW_PWR);
    gpio_sleep_sel_dis(PIN_RF_ANT_SEL);
#endif
}

static const char *ant_name(uint8_t a) { return a == HW_ANT_EXT ? "external (U.FL)" : "the board's"; }

static void hw_log(const char *what)
{
    char gps[8] = "none";
    if (s_hw.gps_rx != HW_NONE) snprintf(gps, sizeof gps, "IO%u", s_hw.gps_rx);
    ESP_LOGW(TAG, "%s: board " BOARD_NAME ", antenna %s, GPS NMEA in %s", what, ant_name(s_hw.antenna), gps);
}

void board_hw_load(void)
{
    nvs_handle_t h;
    board_hw_t r;
    size_t len = sizeof r;
    if (nvs_open("hw", NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_blob(h, "hw", &r, &len) == ESP_OK && len == sizeof r && r.version == 1) {
            if (r.antenna == HW_ANT_EXT && !BOARD_HAS_ANT_SWITCH) r.antenna = HW_ANT_BOARD;
            s_hw = r;
        }
        nvs_close(h);
    }
    antenna_apply();
    hw_log("hardware record");
}

static bool hw_save(void)
{
    nvs_handle_t h;
    if (nvs_open("hw", NVS_READWRITE, &h) != ESP_OK) return false;
    bool ok = nvs_set_blob(h, "hw", &s_hw, sizeof s_hw) == ESP_OK && nvs_commit(h) == ESP_OK;
    nvs_close(h);
    return ok;
}

// A pin a GPS may use on this board: one the board doesn't use itself (the USB pair, the flash pins, BOOT and
// the board's own parts).
static bool gps_pin_ok(int p)
{
    if (p < 0 || p > 23 || p == 12 || p == 13 || p == PIN_BOOT) return false;
#if CONFIG_BOARD_XIAO_C6
    if (p == PIN_RF_SW_PWR || p == PIN_RF_ANT_SEL || p == PIN_STAT_LED) return false;
#elif CONFIG_BOARD_DEVKIT_C6
    if (p == PIN_LED_DIN || p == PIN_FACE1) return false;
#else
    return false;  // (b43: every pin is in use)
#endif
    return true;
}

bool board_hw_cmd(const char *line)
{
    if (strncmp(line, "hw", 2) != 0 || (line[2] && line[2] != ' ')) return false;
    const char *a = line[2] ? line + 3 : "";
    board_hw_t was = s_hw;
    if (!*a) {
        hw_log("hardware record");
        return true;
    } else if (!strcmp(a, "ant=ext") || !strcmp(a, "ant=int")) {
        if (!BOARD_HAS_ANT_SWITCH) {
            ESP_LOGW(TAG, "hw: this board has no antenna switch");
            return true;
        }
        s_hw.antenna = a[4] == 'e' ? HW_ANT_EXT : HW_ANT_BOARD;
    } else if (!strcmp(a, "gps=none")) {
        s_hw.gps_rx = HW_NONE;
    } else if (!strncmp(a, "gps=", 4) && a[4]) {
        char *end;
        long p = strtol(a + 4, &end, 10);
        if (*end || !gps_pin_ok((int)p)) {
            ESP_LOGW(TAG, "hw: IO%s can't be the GPS input on this board", a + 4);
            return true;
        }
        s_hw.gps_rx = (uint8_t)p;
    } else {
        ESP_LOGW(TAG, "hw: '%s'? hw (show), hw ant=ext|int, hw gps=<GPIO>|none", a);
        return true;
    }
    if (!hw_save()) {
        s_hw = was;
        ESP_LOGW(TAG, "hw: save failed, nothing changed");
        return true;
    }
    antenna_apply();
    hw_log("hw: saved");
    return true;
}

// Firmware update over BLE, from the web page (design/ota.md). The image goes into the app slot that isn't
// running; once it is all there, esp_ota_end checks it (its appended SHA-256 and the image format), the boot
// slot is switched, and the button restarts into it. With rollback on (sdkconfig.defaults) the new image starts
// on trial: a reset before ota_confirm() boots the old one again. The page confirms when it reconnects and finds
// the image it sent running.
// ota_begin/ota_data/ota_end/ota_abort are called on the NimBLE host task (ble.c); the flash writes happen on
// a task of this file's own, so the host task never waits on an erase.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { OTA_IDLE = 0, OTA_STARTING, OTA_RECEIVING, OTA_FINISHING, OTA_DONE, OTA_FAILED };
enum {
    OTA_OK = 0,
    OTA_E_BUSY = 1,        // another update is in progress (on another link)
    OTA_E_SIZE = 2,        // larger than an app slot, or empty
    OTA_E_NOT_BUTTON = 3,  // not an app image for this firmware (project name, or not an app image at all)
    OTA_E_FLASH = 4,       // begin or a write failed
    OTA_E_VERIFY = 5,      // esp_ota_end refused the image (corrupt or incomplete)
    OTA_E_ABORTED = 6,     // the page stopped it, or the link went
    OTA_E_RESEND = 7,      // not an error: data out of order or no room; send again from `next`
    OTA_E_TRIAL = 8,       // the running image is still on trial: keep it (confirm) or restart first
    OTA_E_TIMEOUT = 9,     // no data for OTA_IDLE_MS
    OTA_E_SHORT = 10,      // end before all the bytes came
};

typedef struct {
    uint8_t state;   // OTA_*
    uint8_t err;     // OTA_E_*: the last error (OTA_OK while things go well)
    uint32_t size;   // the image's size, as begin said
    uint32_t next;   // the next byte offset wanted
    uint32_t written;  // bytes written to flash (the page's window counts from here)
} ota_status_t;

void ota_init(void (*notify)(void));  // notify: called (any task) when the status changes
int ota_begin(uint32_t size);
int ota_data(uint32_t off, const uint8_t *p, size_t n);
int ota_end(void);
void ota_abort(void);
void ota_status(ota_status_t *s);
bool ota_active(void);        // an update under way (begin to done or failure)
bool ota_restart_due(void);   // done: restart now (main.c, which flushes its logs first)
// The running image is on trial (pending verify): a reset before ota_confirm() goes back to the other slot.
bool ota_trial(void);
bool ota_confirm(void);

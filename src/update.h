// The app's side of a firmware update over BLE (design/update.md). The update itself is done by a separate small
// firmware, the loader (loader/), in the factory partition: a command from the page restarts into it, it writes the
// app partition, and starts the new app on trial.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

const char *update_board(void);           // the board this image is for (BOARD_ENV)
const char *update_loader_version(void);  // the loader's version, "-" if there's none on this board
// The loader has this firmware's Bluetooth address and GATT table, so the page reaches it without choosing again.
bool update_loader_same_address(void);
// Makes the next start the loader's. False if there's no loader: nothing changed.
bool update_boot_loader(void);
// A new image is on trial until this: any reset before it (or a deep sleep) starts the loader. Does nothing after.
void update_keep(void);
// This start is a trial, not over yet (the loop then passes at least once a second, for update_tick).
bool update_on_trial(void);
// Writing the loader, from a page (docs/update.js) by the loader's own service (gatt_table.h; design/update.md): the app
// keeps running, and nothing is chosen to start from it until it's whole. In order, on the host task: ctl (begin: u8 1,
// u32 bytes, then the image's 32-byte update_desc_t; stop: u8 2), then for each chunk data_at and its bytes in as many
// data calls as they come in. True from those: tell the page (ble_ldr_status).
#define UPDATE_STATUS_LEN 16
#define UPDATE_LDR_BEGIN_LEN 37
uint32_t update_ldr_room(void);
bool update_ldr_ctl(const uint8_t *b, size_t n);  // false: not a command
bool update_ldr_data_at(uint32_t off, size_t n);
bool update_ldr_data(const uint8_t *b, size_t n);
bool update_ldr_busy(void);
bool update_ldr_checking(void);
void update_ldr_gone(void);  // the page's link went
void update_ldr_status(uint8_t b[UPDATE_STATUS_LEN]);  // as the loader's own (loader/src/main.c)
// Every loop pass: checks a loader just written; and keeps the image once the radio has been up for UPDATE_TRIAL_MS.
void update_tick(uint32_t now, bool radio);

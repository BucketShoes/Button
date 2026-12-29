// The app's side of a firmware update over BLE (design/update.md). The update itself is done by a separate small
// firmware, the loader (loader/), in the factory partition: a command from the page restarts into it, it writes the
// app partition, and starts the new app on trial.
#pragma once
#include <stdbool.h>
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
// Every loop pass: keeps the image once the radio has been up for UPDATE_TRIAL_MS.
void update_tick(uint32_t now, bool radio);

// What an app image says it's for: placed right after IDF's app description, so it's at the same offset in every
// image (UPDATE_DESC_OFFSET). The app has one (src/update.c); the update loader (loader/) and the update page
// (docs/update.js) refuse an image whose board isn't the one they're writing to.
#pragma once

#define UPDATE_DESC_MAGIC  "CAPTBTN"  // 8 bytes with its 0
// The loader has one too, from 2026-12-30, with this in place of it: a loader with it has the app's Bluetooth address
// and GATT table (gatt_table.h). One without has an address of its own.
#define LOADER_DESC_MAGIC  "CAPTLDR"
#define UPDATE_DESC_OFFSET (24 + 8 + 256)  // esp_image_header_t, the first segment's header, esp_app_desc_t

typedef struct {
    char magic[8];
    char board[24];  // BOARD_ENV (board.h), padded with 0
} update_desc_t;

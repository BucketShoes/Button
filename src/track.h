// Tracker scanning's sighting log: every advertiser heard on the tracker scan, in fixed-rate frames, packed into
// a ring of 4 KB sectors in the "trackers" partition, and read out (or streamed live) over characteristic 11.
// The format is specified in design/tracker-log.md. ble.c runs the scan and feeds this the adverts.
#pragma once
#include <stdbool.h>
#include <stdint.h>

#define TRK_SCAN_ITVL_MS 100  // the tracker scan's interval and window (1M, passive)
#define TRK_SCAN_WIN_MS 90

// Finds the partition and its newest sector, starts the logging task.
void track_init(void);
// Logging wanted (switched on or auto-off, with the radio up): a run starts or ends. From the game loop.
void track_set_on(bool on);

// From the BLE host task:
// One advert report from the tracker scan (addr as on air, least significant byte first).
void track_seen(const uint8_t addr[6], uint8_t addr_type, uint8_t props, int8_t rssi, const uint8_t *data, uint8_t len);
// The tracker scan started or stopped (for the scan fraction).
void track_scan_state(bool on);
// A write to characteristic 11: [0] stop, [1, u32 from] download, [2, u32 from] download and keep streaming.
void track_request(uint16_t conn, const uint8_t *p, uint16_t n);
void track_conn_down(uint16_t conn);

// Tracker scanning's sighting log (design/trackers.md, pieces 4 and 5): every advertiser heard on the legacy
// 1M scan, in fixed-rate frames (heard or not, peak RSSI, once or more), packed into a ring of 4 KB sectors
// in the "trackers" partition, and sent to a page that asks for it. The frames are closed and written by a
// task of its own; ble.c feeds it advert reports and says when the tracker scan is running.
//
// The format is specified in design/trackers.md, "Sighting log format". In short:
// Sector: a header (byte-aligned, little-endian), then a bitstream of frames, MSB first:
//   0 u32 magic "TRK1"   4 u32 sequence   8 i64 network ms and 16 i64 uptime ms at its first frame's start
//   24 u16 frame ms   26 u8 format (1)   27 u8 bits 0-3 scan fraction period (log2 frames; 15: only in headers),
//   bit 4: continues the previous sector's run   28 u8 the previous sector's last scan fraction (0-100; 0xFF none)
//   29 u8 reserved   30 u16 scan interval ms   32 u16 scan window ms   34 u16 nodes in the set
//   36 u16 header length (where the bitstream starts)   38 u16 this button's node id   40 the set's nodes
// Node: 6 address (as on air, least significant byte first), address type (0-3; 0xFF never), advert properties
// (the extended report's props: connectable 1, scannable 2, directed 4, scan response 8, legacy 16), u16 company
// id of the first manufacturer data (0xFFFF none), u16 first 16-bit service UUID (0 none), flags (1: a button, by
// its 128-bit service UUID), name length (0-8), then the name.
// Frame: a bit per node in the set, 0 heard, 1 not; a bit, 0 adding, 1 not; if adding: 5 bits count-1, then each
// new node (the node bytes above, then its sighting byte: it was heard this frame, and joins the end of the set
// for the frames after); then a sighting byte per node heard, in set order.
// Scan fraction: not part of a frame; after every 2^period'th frame of the sector, 7 bits (0-100 %, since the last
// one or the sector's start; 127: never written).
// Sighting byte: bit 7 heard more than once, bits 0-6 the peak RSSI as -dBm (1-126; 127 reserved); 0: the node
// leaves the set after this frame (not heard for long enough that re-adding it later costs less).
// Erased flash (all ones) therefore reads as frames with nothing heard, nothing added, nothing removed and no
// scan fraction, so a sector's unwritten tail, or one cut short by a reboot, never changes the node set; the
// next sector's start says where its frames end. Each byte is written once, whole: a reboot loses at most the
// last 7 bits written.
#pragma once
#include <stdbool.h>
#include <stdint.h>

#define TRK_FRAME_MS 1000
#define TRK_FRAC_PERIOD 8       // scan fraction every 2^n frames (8: every 256)
#define TRK_SCAN_ITVL_MS 100    // the tracker scan's interval and window (1M, passive, all three channels in turn)
#define TRK_SCAN_WIN_MS 90

// Finds the partition and the newest sector, starts the task. svc_uuid: the buttons' 128-bit service UUID
// (as on air), to flag buttons. node_id: this button's (0 until the radio is up: track_set_node later).
void track_init(const uint8_t svc_uuid[16]);
void track_set_node(uint16_t node_id);
// Logging on or off (switched on or auto-off). A run of frames starts a fresh sector.
void track_set_on(bool on);

// From the BLE host task:
// One advert report from the tracker scan.
void track_seen(const uint8_t addr[6], uint8_t addr_type, uint8_t props, int8_t rssi, const uint8_t *data, uint8_t len);
// The tracker scan started or stopped (for the scan fraction).
void track_scan_state(bool on);
// A page asked for the log (op 1: every sector from sequence `from` on; op 0: stop).
void track_request(uint16_t conn, uint8_t op, uint32_t from);

// The scan log (design/logging.md): what this button hears, span by span (SLOG_SPAN), and its FTM ranges and links, in a
// flash ring of its own ("scanlog" partition), for tuning after a game. Raw-ish on purpose: a debug log.
// Kept apart from the timeline (tlog.c), which is the game's events; nothing in here is read back by the firmware.
// Everything runs on the game loop.
#pragma once
#include <stdbool.h>
#include <stdint.h>

// Record types (u8 type, u8 len, then len bytes). 0xFF is erased flash: the end of a sector's records.
enum {
    // Scan-log version 3 (2026-12-24, the sector header's version byte): the sector header (24 bytes) ends with the
    // i64 network ms of the sector's start (-1: none yet). Every SPAN record is a span of the radio schedule (ftm.c,
    // ftm_span: a tracker period of the network's period, or the mesh scan when it has time of its own; windows are
    // gaps, as nothing is heard in them), and SYNC records say which: a reader works the spans out from the SYNC and
    // the schedule (design/logging.md). A SYNC comes before a sector's first SPAN, and before any SPAN that isn't the
    // schedule's next span after the one before it.
    SLOG_TIME = 1,   // (versions 1 and 2) i64 network ms, u32 uptime ms: the next SPAN record's start; version 2 (14
                     // bytes) u16 ms: the length of each SPAN record after it (12 bytes: 1000 ms)
    SLOG_SYNC = 6,   // (version 3) u32 network ms, low 32 bits, of the next SPAN record's start (its high bits: the
                     // ones that put it nearest the sector header's time), then the schedule (ftm_sync): u8 bits 0-1
                     // the mesh scan's phase (config_t.mesh_phase), bit 2 both ways, bit 3 a schedule (this node in
                     // it: otherwise spans of the period from each 2^24 ms epoch's start), u16 period ms, u8 tracker
                     // periods per window, u8 slots per cycle, u8 nodes, u16 a sum of the node list
    // SLOG_SPAN (called SEC until 2026-12-23; then always 1000 ms; version 2: TIME's length each, following the
    // schedule): a span of scanning.
    SLOG_SPAN = 2,   // a span of scanning (from the previous TIME, or the end of the previous SPAN): u8 listening % (0..100),
                     // u8 nb, u8[nb] bitmap of slots heard (slot k: byte k/8, bit k%8), then a byte per slot heard,
                     // in slot order: bits 2-7 the loudest RSSI (scan.h, SCAN_RSSI_*), bits 0-1 how many adverts
                     // (0: 1, 1: 2, 2: 3-4, 3: 5 or more, i.e. faster than 200 ms on average). From 2026-12-15
                     // both are booked by when they happened (adverts by their arrival, listening from the scan's
                     // own starts and stops); before, by the game loop's passes (in auto-off about once a second:
                     // what came between the last pass before a span's end and its first pass after went in the
                     // wrong span, and listening was the state at each pass)
    SLOG_SLOT = 3,   // a slot's device: u8 slot, u8 info (bits 0-1 address type, 2-7 kind), u8[6] address,
                     // u16 company id (0: none), u8 name length, name (up to 8), u8 advert interval (scan_iv_code;
                     // from 2026-12-09). When it's taken, when its kind or name is learnt, and again every 10
                     // minutes while heard (the ring loses the first)
    SLOG_FTM = 4,    // a session this button started (slog_ftm_t)
    SLOG_FRAMES = 7, // (from 2026-12-30) each frame of the session in the FTM record just before it: u16 peer, then per
                     // frame u8 its dialog token, i8 RSSI, u24 round trip in ps (all ones: none)
    SLOG_LINKS = 5,  // every minute: n x (u16 node, i8 RSSI, u8 PHY: 1 1M, 2 2M, 3 Coded)
};

typedef struct __attribute__((packed)) {
    uint16_t peer;
    uint8_t status;     // wifi_ftm_status_t; 0xFE: no result within its turn
    uint16_t cm;        // IDF's distance estimate (raw: no offset taken off)
    uint16_t rtt_raw;   // ns, average round trip
    uint16_t rtt_est;   // ns
    uint8_t frames;     // report entries
    uint8_t valid;      // entries with a round trip
    int8_t rssi;        // dBm, average over the valid entries (0: none)
    uint8_t spread;     // half the range of the round trips, as distance, 5 cm units (255: unknown)
    uint16_t ms;        // from asking to the result
    // From 2026-12-14: the round it was in. Bits 0-1: 0 a usual round, 1 a test round with every initiator asking at
    // once, 2 one at a time. Until 2026-12-14 15:00: bits 2-3 when it asked after the responder's AP came up (0: -100
    // ms, +200 until 12:50; 1: +20, 2: +500, 3: +900), bits 4-7 its place in the order (one at a time: that many beacon
    // intervals, 1024 ms, later). From then: bits 2-3 -1000, -300, -100, +20 ms (-600 for -1000 from 15:45; from 16:15
    // +20, +10-20, +50-70, +100 ms); bits 4-5 the beacon interval (0: 1000 TU, 1: 300, 2: 100).
    // From 2026-12-15 (slots, ftm.c): bits 0-1 3; bits 2-3 a tuning build's call time (FTM_SWEEP: 40, 70, 100, 150 ms
    // after the window's start; 0 otherwise); ms: from the call to the result. With FTM_ALL (every node a responder
    // and ranging every other, one after another in a random order): bit 4 set, bits 5-7 its place in that order; from 2026-12-15 14:30 bits 2-3 the crash test's mode (ftm.c MODE_*: 0 called
    // at once, report by get_report; 1 50 ms after; 2 at once, report from the event). From 2026-12-17 (the round
    // robin, ftm.c): bits 0-4 all set, bits 5-7 the session's place in this node's order. From 2026-12-18, the CSMA
    // test build (ftm.c FTM_CSMA_TEST, removed 2026-12-20): bits 0-4 0x10 alone in its round, 0x11 with another session on its channel,
    // 0x12 with one on the adjacent channel; bits 5-7 its place.
    uint8_t test;
    // From 2026-12-18 the responder's channel (0: not known), then until version 3 a u32 (21 bytes; versions 1 and
    // 2): the window's slot number (version 1; its time: slot x the slot length), then its zero in 100 ms (version
    // 2). From version 3, 17 bytes: its time is the window's, from the SYNC and the schedule, after the record's
    // span (the window it was in is the next one after the last SPAN record before it).
    uint8_t ch;
} slog_ftm_t;

void slog_init(void);
// Every game-loop pass: a SPAN record each span while scanning; LINKS each minute. allowed: on or auto-off
// (what's buffered is written when it stops); battery_ok: not dead or overdischarged (otherwise nothing more is
// written at all, and what's buffered is dropped).
void slog_tick(uint32_t now, int64_t net_ms, bool allowed, bool battery_ok);
void slog_ftm(const slog_ftm_t *r);
void slog_frames(const uint8_t *b, int n);
void slog_flush(void);   // what's buffered, to flash (before deep sleep, and before a download)
void slog_erase(void);   // a new epoch: what's there is no longer downloaded, and is overwritten as it goes round
// Download: the sectors of this epoch in order, oldest first. slog_info: u32 epoch, u32 oldest seq, u32 newest
// seq, u16 sectors, u32 partition bytes (18 bytes). slog_next: the first sector with a seq after `after` (its
// seq, -1: none); slog_used: how many bytes of a sector are header and records; slog_read: raw bytes.
int slog_info(uint8_t *out);
int slog_next(uint32_t after, uint32_t *seq);
int slog_used(int sector);
int slog_read(int sector, int off, uint8_t *out, int max);

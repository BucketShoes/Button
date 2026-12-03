// Radio and wake counters, for auditing where radio time and awake time go.
// Two sets: since the start, and the last phone-free stretch (from the last phone link going away, or
// the start, to the next phone link appearing), so a page that connects after a quiet spell reads a
// clean window that its own link didn't disturb. Read over BLE (the stats characteristic) and logged
// once a minute.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { STATS_KIND_BUTTON = 0, STATS_KIND_PHONE = 1, STATS_KINDS };  // link kinds (unknown counts as phone)
enum { STATS_TYPES = 6 };                                          // mesh frame types 1..6
enum { STATS_HIST = 8 };
// Why a due scan didn't start: powered off (slow adverts), a connect in progress, connections full,
// a scan already active (in the host's view), the start call failed.
enum { SKIP_SLOW, SKIP_CONNECTING, SKIP_FULL, SKIP_ACTIVE, SKIP_ERROR, STATS_SKIPS };
// What the 5 s check found wrong with the scan chain: no scan scheduled (nothing would ever start one),
// a connect attempt that never reported back, a scan that never reported its end.
enum { HEAL_NO_TIMER, HEAL_CONNECTING, HEAL_SCAN, STATS_HEALS };

// Scan chain log (RAM only: the last SCANLOG_N steps, read with the stats).
enum {
    SL_SCAN = 1,      // a scan started
    SL_SCAN_DONE,     // it ran its time
    SL_SKIP,          // a due scan didn't start: arg SKIP_*
    SL_SCAN_FAIL,     // the start call failed: arg its error
    SL_CONNECT,       // connecting to a button it heard: arg the low byte of its node id
    SL_CONNECTED,     // our connect was made
    SL_CONNECT_FAIL,  // our connect failed or timed out: arg the status (low byte)
    SL_INCOMING,      // a link we didn't start (we're peripheral): arg 1 if a connect of ours was pending
    SL_HEAL,          // the 5 s check put the chain right: arg HEAL_*
};
#define SCANLOG_N 13  // wake lengths: <0.5, <1, <2, <5, <10, <20, <50, >=50 ms

// The characteristic's layout (little-endian u32s, after a 4-byte header: u8 version 1, u8 words per
// set, u16 0; then the phone-free set, then the since-start set).
typedef struct {
    uint32_t ms;                  // span covered
    uint32_t wakes;               // light-sleep wakes
    uint32_t awake_ms;            // time out of light sleep
    uint32_t wake_hist[STATS_HIST];
    uint32_t kind_frames[STATS_KINDS][2];  // [kind][0 tx, 1 rx] network frames (ATT values)
    uint32_t kind_bytes[STATS_KINDS][2];
    uint32_t type_frames[STATS_TYPES][2];  // [type-1][0 tx, 1 rx]
    uint32_t type_bytes[STATS_TYPES][2];
    uint32_t scans, scan_ms;      // Coded scans started, time spent in them
    uint32_t connects, connected;  // connections to buttons tried (as central), and made
    uint32_t scans_done;          // scans that ended by running their time (the host's "complete")
    uint32_t scan_skips[STATS_SKIPS];  // due scans not started, by reason (SKIP_*)
    uint32_t heals[STATS_HEALS];  // the scan chain put right by the 5 s check, by what was wrong (HEAL_*)
} stats_t;

void stats_wake_exit(uint32_t slept_us);     // light-sleep exit, with the time slept (IRAM, sleep callback)
void stats_wake_enter(void);                 // light-sleep entry (IRAM, sleep callback)
void stats_frame(int kind, int type, bool rx, size_t bytes);
void stats_scan(bool start);                 // a Coded scan started / ended
void stats_scan_done(void);                  // a Coded scan ran its time
void stats_scan_skip(int why);               // a due scan didn't start (SKIP_*)
void stats_heal(int what);                   // the scan chain put right (HEAL_*)
void stats_scanlog(uint8_t ev, uint8_t arg); // a scan-chain step (SL_*)
void stats_connect(bool made);               // a connect to a button tried / made
void stats_phones(int n);                    // phone links now (the phone-free window follows it)
size_t stats_read(uint8_t *buf, size_t max); // the characteristic's value
void stats_log(uint32_t now_ms);             // call often: logs the last minute's counts once a minute

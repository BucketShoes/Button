// Radio and wake counters, for auditing where radio time and awake time go.
//
// Since the start, split by what the button was doing, so states that differ a lot don't swamp each
// other: on (and peek), auto-off and off, each only while no phone link and no USB host was connected,
// and a fourth set for the time with a phone link or a USB host (that keeps the chip awake) in any
// state. The four add up to everything since the start. Read over BLE (characteristic 8; the details
// and the scan chain log on characteristic 10) and logged once a minute.
//
// Airtime is an estimate, from the schedule the button has set up and the frames it sent and received,
// not from the radio: per advert event its packets and the listening after them; per connection event
// one empty packet each way (as peripheral, only every latency+1 events); a frame's bytes on top (it
// rides in an event, in place of the empty packet); scans and connect attempts as receive time. Not
// counted: radio ramp-up and turnaround, retries, scan responses, extra events to send data on links
// with latency. A link's packets are counted at its PHY (2M, 1M, Coded S2 or S8: ours, the peer's taken as the
// same); adverts on Coded as S8. Mesh scans on 1M count as scan receive time, not in scans/scan_ms. A change of
// power state is seen up to 5 s late by the schedule part.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { STATS_KIND_BUTTON = 0, STATS_KIND_PHONE = 1 };  // link kinds (unknown counts as phone)
enum { STATS_TYPES = 6 };                              // mesh frame types 1..6
enum { STATS_HIST = 8 };  // wake lengths: <0.5, <1, <2, <5, <10, <20, <50, >=50 ms
// The sets: by power state while no phone or USB host, then phone or USB host (any state).
enum { STATS_ON, STATS_AUTO, STATS_OFF, STATS_ATTACHED, STATS_SETS };
// Airtime categories.
enum { AIR_LEGACY, AIR_CODED, AIR_LINKS, AIR_DATA, AIR_SCAN, STATS_AIR };
// Why a due scan didn't start: powered off (slow adverts), a connect in progress, connections full,
// a scan already active (in the host's view), the start call failed.
enum { SKIP_SLOW, SKIP_CONNECTING, SKIP_FULL, SKIP_ACTIVE, SKIP_ERROR, STATS_SKIPS };
// What the 5 s check found wrong with the scan chain: no scan scheduled (nothing would ever start one),
// a connect attempt that never reported back, a scan that never reported its end.
enum { HEAL_NO_TIMER, HEAL_CONNECTING, HEAL_SCAN, STATS_HEALS };

// Scan chain log (RAM only: the last SCANLOG_N steps, read with the details).
enum {
    SL_SCAN = 1,      // a mesh scan started: arg 0 on Coded, 1 on 1M
    SL_SCAN_DONE,     // it ran its time
    SL_SKIP,          // a due scan didn't start: arg SKIP_*
    SL_SCAN_FAIL,     // the start call failed: arg its error
    SL_CONNECT,       // connecting to a button it heard: arg the low byte of its node id
    SL_CONNECTED,     // our connect was made
    SL_CONNECT_FAIL,  // our connect failed or timed out: arg the status (low byte)
    SL_INCOMING,      // a link we didn't start (we're peripheral): arg 1 if a connect of ours was pending
    SL_HEAL,          // the 5 s check put the chain right: arg HEAL_*
};
#define SCANLOG_N 13

// One set (characteristic 8: u8 version 2, u8 words per set, u8 sets, u8 0; then the sets in the
// order above, little-endian u32s).
typedef struct {
    uint32_t ms;                     // time spent in it
    uint32_t wakes;                  // light-sleep wakes
    uint32_t awake_ms;               // time out of light sleep
    uint32_t wake_hist[STATS_HIST];
    uint32_t tx_frames, tx_bytes;    // network frames (ATT values) sent, all links
    uint32_t rx_frames, rx_bytes;    // and received
    uint32_t phone_tx_bytes, phone_rx_bytes;  // of which on phone links
    uint32_t scans, scan_ms;         // Coded scans started, time spent in them (mesh scans on 1M aren't counted here)
    uint32_t air_ms[STATS_AIR][2];   // estimated airtime by category (AIR_*): [0] transmit, [1] receive
} stats_t;

// Since the start only (characteristic 10: u8 version 1, u8 words, u16 0; these u32s; then the scan
// chain log: u8 count, u8 0, u16 now; entries oldest first, u16 time, u8 step, u8 arg; 100 ms units).
typedef struct {
    uint32_t type_bytes[STATS_TYPES][2];  // [type-1][0 tx, 1 rx] network frame bytes by mesh frame type
    uint32_t connects, connected;  // connections to buttons tried (as central), and made
    uint32_t scans_done;           // scans that ended by running their time (the host's "complete")
    uint32_t scan_skips[STATS_SKIPS];  // due scans not started, by reason (SKIP_*)
    uint32_t heals[STATS_HEALS];   // the scan chain put right by the 5 s check, by what was wrong (HEAL_*)
} stats_detail_t;

void stats_wake_exit(uint32_t slept_us);     // light-sleep exit, with the time slept (IRAM, sleep callback)
void stats_wake_enter(void);                 // light-sleep entry (IRAM, sleep callback)
void stats_frame(int kind, int type, bool rx, size_t bytes);
void stats_air(int cat, uint32_t tx_us, uint32_t rx_us);  // estimated airtime (AIR_*)
void stats_scan(bool start);                 // a Coded scan started / ended
void stats_scan_done(void);                  // a Coded scan ran its time
void stats_scan_skip(int why);               // a due scan didn't start (SKIP_*)
void stats_heal(int what);                   // the scan chain put right (HEAL_*)
void stats_scanlog(uint8_t ev, uint8_t arg); // a scan-chain step (SL_*)
void stats_connect(bool made);               // a connect to a button tried / made
void stats_phones(int n);                    // phone links now
void stats_power(int pwr, bool usb_host);    // the power state (STATS_ON, _AUTO, _OFF), and a USB host
// fn brings the schedule-based airtime up to date; called before the set changes and before a read.
void stats_set_accrue(void (*fn)(void));
size_t stats_read(uint8_t *buf, size_t max);         // characteristic 8
size_t stats_read_detail(uint8_t *buf, size_t max);  // characteristic 10
void stats_log(uint32_t now_ms);             // call often: logs the last minute's counts once a minute

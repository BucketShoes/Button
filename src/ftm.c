#include "ftm.h"
#include <stdlib.h>
#include <string.h>
#include "ble.h"
#include "slog.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_random.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "esp_rom_sys.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "ftm";

// The schedule (design/map.md, "Ranging"): slots back to back on network time, from network time 0, each SLOT_LISTEN_MS
// plus a Wi-Fi window. A slot's window comes first: one node is the responder (its SoftAP up, FTM responder on, from
// the window's start to its end) and every other node ranges it, all at once (each its own station, started at the
// window's start and stopped at its end). Then SLOT_LISTEN_MS with Wi-Fi stopped, for the BLE device scan. The BLE
// device scan is held for the whole window on every node in it, so the scan log's seconds (SLOG_SEC_MS, on network
// time) are each all scanning or all not. Which node responds: the next fixed node in their order and the next mobile
// node in theirs, in turn (only one kind: just those). Every node works it all out the same way from the same list
// of nodes, so it needs no messages: the list is every node whose place event says it can range, not known to be off.
// "Zero" below is a window's start on network time: the BLE device scan is held, and the responder's and the
// initiators' esp_wifi_start() are called, then.
#ifndef SLOT_LISTEN_MS
#define SLOT_LISTEN_MS 1000   // (TEMPORARY, crash test: more windows. Usually 8000) the BLE device scan between windows:
#endif                        // 8000 hears a tracker advertising every 3500 ms twice
#define WIN_BASE_MS 700       // a window: this, plus WIN_EACH_MS per initiator, rounded up to whole scan-log seconds
#define WIN_EACH_MS 100       // (with 2-4 nodes, 1000 ms). A session not done by the window's end is ended and counted
#ifndef FTM_CALL_MS
#define FTM_CALL_MS 60        // initiators call esp_wifi_ftm_initiate_session() this long after zero
#endif
#ifndef FTM_SWEEP
#define FTM_SWEEP 1           // (tuning builds: 1 cycles the call time through SWEEP_CALL_MS, five slots each)
#endif
static const int16_t SWEEP_CALL_MS[4] = {40, 70, 100, 150};
#ifndef FTM_ALL
#define FTM_ALL 1             // (test build) every window: every node an AP and FTM responder and a station at once
                              // (APSTA), ranging every other node one session after another, in a random order of its
                              // own each window, the first at ALL_CALL_MS plus 0-ALL_JITTER_MS after zero (50-70), each next
                              // ALL_GAP_MS after the last's result is in, until the window's end. Two directions a pair.
#endif
#ifndef FTM_SPLIT
#ifndef FTM_XCH
#define FTM_XCH 8             // (test build; 7: the pairs-at-once and wide-jitter star tests), 2026-12-16) cross channel (IDF: a session off the station's/AP's channel
#endif                        // is a single burst, ASAP). 1: each window every node's AP on one of XCH_CH (by its place
                              // and the slot), ranging only the nodes on other channels. 2: each window half the nodes
                              // are responders only, AP on channel 11, and the other half initiators, AP on channel 1,
                              // ranging every responder; the halves by one bit of the place (bit slot % bits), the
                              // direction flipped every `bits` slots. frm_count per session at random from XCH_FRM;
                              // waits 0/get/0 in 75% of windows, 50/get/50 in the rest
static const uint8_t XCH_CH[3] = {1, 6, 11};
static const uint8_t XCH_FRM[3] = {8, 0, 16};
static uint8_t s_ap_ch = 11;            // this window's AP (and station) channel
static uint8_t s_order_ch[32];               // each responder's channel, as s_order
static uint8_t s_frm;                   // this session's frm_count
// FTM_XCH 3 (2026-12-16): a fixed schedule of steps, for the most sessions a window. Phase p colours each node by bit
// p of its place in the node list: light (0) AP on channel 1, dark (1) on 11. Each phase: light nodes range dark ones
// (light i to dark i + d, one step per d), then dark range light; so in a step no two initiators call the same
// responder, and every pair differing in bit p is ranged both ways. Between phases every node moves its AP to its
// colour for the next phase (timed). A session not reported by XCH3_DEADLINE_MS after its call is ended. No waits.
#define BAD_WAIT_MS 40        // after a session with no result (ended at the deadline, status 5 ...), at least this before
                              // the next call: overnight every crash came after one (most after a deadline end)
#define XCH3_FIRST_MS 60      // the first step, after zero
#define XCH3_STEP_MS 90       // a step
#define XCH3_DEADLINE_MS 85   // after the call: not reported by then, ended (IDF's retry would take about 550 ms; a
                              // burst missing frames reports about 67 ms after the call). Then its status-6 report is
#define XCH3_ENDED_MS 30      // waited for, up to this, before the next call (calling at once spoilt the next one)
static int32_t s_ended_at = -1;         // FTM_XCH 3: when this session was ended (after zero; -1: not)
#define XCH3_RECOLOR_MS 60    // from the colour change to the next phase's first step
static int16_t s_order_at[32];          // each call's time after zero, as s_order
static int16_t s_recolor_at[32];        // FTM_XCH 3/4: when to change colour (after zero), and to which channel
static uint8_t s_recolor_ch[32], s_recolor_n, s_recolor_i;
// FTM_XCH 4 (2026-12-16): star steps, to measure one responder with several initiators at once. Step k: node k
// responds, AP on channel 11; every other node's AP on channel 1 (a colour change at each step's start), and the m
// nodes after k (k+1 .. k+m, wrapping) initiate to it at once (jitter below). m = 1 + slot % 3, so every node
// agrees and the windows rotate through 1, 2 and 3 at once. Deadline and no waits as FTM_XCH 3.
#define XCH4_FIRST_MS 60      // the first step's colour change, after zero
#define XCH4_CALL_MS 10       // from a step's colour change to its calls
#define XCH4_STEP_MS 130      // a step (calls with up to 4 ms jitter, 85 ms deadline, 30 ms for an ended session's report)
#define XCH4_JIT_MS 4         // each call: a random 0 .. 3 ms on the step's call time, and 0-999 us (as every call), so
                              // 0-4 ms to the us: frames within a burst are about 4 ms apart; more only misaligns steps
static uint8_t s_xch4_m;            // this window's initiators per responder
// FTM_XCH 5 (2026-12-16): parked initiators, round robin. Every AP sits on XCH5_HOME (responding); a node initiating
// in a round moves only its own AP to the park channel at the round's start (its station follows; the session to a
// responder on HOME is then off-channel, a single ASAP burst) and back to HOME when it next responds. Rounds by the
// circle method on the node list (place n-1, or a dummy for odd n, at the centre): every pair once in n-1 rounds (n
// even), then again with roles swapped. By slot: park channel 2 (next to HOME) or 6, rounds of 130 or 100 ms. A
// colour change never ends a session: it waits for the session's report (deadline as FTM_XCH 3).
#define XCH5_HOME 1
#define XCH5_FIRST_MS 60      // the first round's start, after zero
#define XCH5_CALL_MS 5        // from a round's start (and the colour change, about 2 ms) to its call
static const uint8_t XCH5_PARK[2] = {2, 6};
static const int16_t XCH5_ROUND_MS[2] = {130, 100};
static uint8_t s_xch5_park;
// FTM_XCH 6 (2026-12-17): FTM_XCH 5's rounds and parking, with the handover doc's three ideas as variants, all by
// slot so every node agrees (slot % 12):
//  channels (slot % 2): 0 every node's home channel 1, initiators parking on 7 (the middle) for their sessions (as
//    FTM_XCH 5); 1 one home each, from XCH6_PLAN by place in the node list, and no node ever moves (its own home
//    already differs from every target's, which is all ASAP needs). The plan keeps responders that run at the same
//    time as far apart in frequency as it can: found by a search over these rounds (2026-12-17). Odd counts: at least
//    6 apart at 5 nodes, 4 at 7, 3 at 9, 2 at 11 and 13 (6 at once in 13 channels: as far as they go). Even counts
//    are worse (1 apart from 8 up): the centre node runs with every other at some point, so it can't be clear of all.
// (2026-12-17, overnight crash test of skip and fail-faster: channels always the plan, no stagger; by slot % 4:
//  skip (slot % 2) and the deadline (XCH6_DEADLINE_MS[(slot / 2) % 2]: 85 ms, or 70, failing faster).)
//  stagger ((slot / 2) % 2): 0 every pair of a round calls at its start; 1 odd pairs (by place in the round) call
//    XCH6_STAGGER_MS later, so neighbouring channels don't burst together.
//  skip ((slot / 4) % 2): 1 a call more than XCH6_SKIP_MS past its planned time isn't made (never a session ended:
//    it just isn't started), and the node goes on to its next step; 0 a late call is made late.
#define XCH6_PARK 7
#define XCH6_ROUND_MS 100
#define XCH6_STAGGER_MS 18
#define XCH6_SKIP_MS 15
static const uint8_t XCH6_PLAN[14][13] = {
    [2] = {1, 13}, [3] = {1, 7, 13}, [4] = {13, 9, 1, 5}, [5] = {9, 2, 13, 7, 1}, [6] = {1, 8, 3, 10, 5, 13},
    [7] = {12, 1, 5, 9, 13, 2, 7}, [8] = {12, 2, 6, 13, 1, 4, 8, 10}, [9] = {4, 7, 10, 13, 2, 5, 8, 12, 1},
    [10] = {1, 12, 9, 7, 2, 13, 11, 8, 3, 5}, [11] = {1, 12, 9, 7, 4, 2, 13, 11, 8, 5, 3},
    [12] = {8, 6, 4, 13, 11, 9, 7, 5, 3, 12, 10, 1}, [13] = {9, 11, 13, 2, 4, 6, 8, 10, 12, 1, 3, 5, 7}};
static uint8_t s_xch6_chans, s_xch6_stag, s_xch6_skip, s_xch6_home;
static int16_t s_deadline = XCH3_DEADLINE_MS;  // (FTM_XCH 6: this window's, XCH6_DEADLINE_MS by slot)
static const int16_t XCH6_DEADLINE_MS[2] = {85, 70};
// FTM_XCH 7 (2026-12-17): two tests, by slot % 6, at whatever Wi-Fi power is set (the bench: the lowest).
//  0-3, pairs at once: FTM_XCH 5's rounds (4 nodes: 2 pairs a round, every pair both ways in 6), both pairs called
//    at the same planned time (only the 0-999 us every call has, and the clocks' few ms). The round's first pair's
//    responder on XCH7_CH, the second's XCH7_SEP[kind] channels above it; initiators park on XCH7_PARK. Kind 0:
//    the first pair alone (the second doesn't call), the baseline. So: does CSMA interleave two bursts on one
//    channel (gap 0), and what does 1 channel apart (no preamble to defer to) or 5 apart do.
//  4-5, star with wide jitter: step k, node k responds on XCH7_CH, the 2 nodes after it each call at a random 0-59 ms
//    (to the us) into the step: who gets the range, by how far apart the calls were.
#define XCH7_CH 3
#define XCH7_PARK 13
#define XCH7_FIRST_MS 60
#define XCH7_CALL_MS 15       // after a round's colour change: more than the clocks' few ms, so the responder has moved
#define XCH7_ROUND_MS 140
#define XCH7_STEP_MS 200      // star: 60 ms of jitter, 85 deadline, 30 for an ended session's report, margin
#define XCH7_JIT_MS 60
static const uint8_t XCH7_SEP[4] = {0, 0, 1, 5};
static uint8_t s_xch7_kind;
// FTM_XCH 8 (2026-12-17): free-running round robin, for any number of nodes. Each window the node list is put in a
// fresh random order (seeded by the slot, so every node gets the same one); places in it give the home channels
// (XCH6_PLAN; above 13 nodes they repeat) and the circle-method rounds (FTM_XCH 5's, both ways). A node's initiating
// rounds come in runs (consecutive rounds as initiator). By slot % 3:
//  0 lockstep: every call at its round's planned time (rounds of XCH8_ROUND_MS), the baseline;
//  1 free-running: a run's first call at its planned time, each next one as soon as the last has reported (the waits
//    after a failure and an ended session stay);
//  2 free-running, with a role guard: a session is not started if it can't be done (XCH8_NEED_MS) before this
//    node's next responding round starts; that target is skipped for this window.
// Homes never move up to 13 nodes. Above, a node whose target shares its home moves its own AP to a park channel
// (6 above the target's) just before the call, and back home after it.
#define XCH8_FIRST_MS 60
#define XCH8_ROUND_MS 100
#define XCH8_CALL_MS 5
#define XCH8_NEED_MS 45       // a full burst reports 31-39 ms after the call
static uint8_t s_xch8_mode, s_xch8_home;
static bool s_order_first[32];        // FTM_XCH 8: the first call of a run (made at its planned time)
static int16_t s_order_due[32];       // FTM_XCH 8: when this node next responds, after zero (its run's end)
static uint8_t xch8_home(int k, int n)
{
    if (n < 2) return 1;
    return n <= 13 ? XCH6_PLAN[n][k] : XCH6_PLAN[13][k % 13];
}
static uint8_t xch6_home(int k, int n)
{
    if (s_xch6_chans == 0 || n < 2 || n > 13 || k >= n) return 1;  // (over 13: not planned yet)
    return XCH6_PLAN[n][k];
}
static int16_t s_xch5_round;
#define FTM_SPLIT 0           // (crash test) all at once split in two: half the nodes responders only (AP), half
                              // initiators only (station), swapping each slot (by place in id order: even places
                              // respond in even slots); each initiator ranges every responder, one after another
#endif
#define ALL_CALL_MS 50
#define ALL_JITTER_MS 20
#ifndef ALL_GAP_MS
#define ALL_GAP_MS 50          // after one session's result, before calling the next (mode 1)
#endif
// (crash test) Each session's mode, chosen at random as it's scheduled: 0 the next called at once after the last's
// result, report by esp_wifi_ftm_get_report(); 1 the same, ALL_GAP_MS after; 2 at once, the report from the
// event's ftm_report_data (use_get_report_api false; freed by us). A window's first session: 0 or 2 (no gap to have).
enum { MODE_NOW = 0, MODE_GAP = 1, MODE_EVENT = 2 };
static uint8_t s_mode;
#ifndef ALL_VARIANT
#define ALL_VARIANT 0         // (crash test) every session this variant (MODE_*); -1: each at random
#endif
static volatile bool s_ev_report;  // the running session was called with use_get_report_api false
#define START_LATE_MS 100     // a window this node comes to later than this after zero is sat out (woke late, the
                              // clock jumped, or it just started)
#define BEACON_TU 100         // the responder's beacon interval: IDF's least and default. The initiators' first bursts
                              // are spaced about a third of it apart (2026-12-14: 1000, 300 and 100 TU)
#define FRM_COUNT 16          // FTM frames asked for per session (IDF made it 2 bursts of 8 on hardware)
static uint8_t s_tx_qdbm = 34;  // (ftm_tx_power: the setting, config_t.wifi_tx_qdbm)
#define MAX_NODES 32
#define RANGES 256


#define NB_MAX 10
typedef struct {
    bool used, place, off;
    uint16_t id;
    uint8_t mode, flags, mac[6];
    uint8_t nn;
    uint16_t nb[NB_MAX];  // its working links, from its latest status
} peer_t;
static peer_t s_peer[MAX_NODES];

static bool s_inited, s_on;
static bool s_started, s_hold;
static volatile bool s_ready;  // the station has started (Wi-Fi event)
static uint16_t s_me;
static uint8_t s_self_mode;
static void *s_notify;  // the game loop's task: woken when a result comes in or the station starts (ftm_wake_in)

// The window this node is in (s_win 0: none). Times in local ms are from esp_timer, for the window's log line.
enum { SESS_NONE, SESS_WAIT, SESS_RUNNING, SESS_DONE };
static int64_t s_win, s_win_end, s_last_win;  // its zero and end (network ms); the last one started or sat out
static int64_t s_period;  // a slot (SLOT_LISTEN_MS + the window), with the node list as it last was
static uint64_t s_slot;   // the window's slot number (zero / s_period)
static uint16_t s_resp;   // the responder (s_me: this node)
static int s_call_ms;     // when the initiators call, after zero
static uint8_t s_code;    // slog_ftm_t.test
static uint8_t s_sess;    // this node's session, as an initiator (SESS_*)
static uint32_t s_w0;     // local ms at zero (when this node started the window)
static int32_t s_start_took, s_call_at, s_res_at;  // ms: esp_wifi_start() itself; the call and the result after zero (-1: none)
static uint8_t s_res_status;
static volatile int64_t s_ap_tsf, s_ap_tsf_us;  // (crash test) the AP's TSF at AP_START, and esp_timer us then: beacons
                                                // go out at TSF multiples of BEACON_TU x 1024 us
static volatile uint32_t s_sta_ev, s_ap_ev;  // local ms of IDF's STA_START / AP_START (0: not yet this window)
static uint16_t s_list_sum;  // the node list's sum, to log it when it changes
static uint16_t s_order[MAX_NODES];  // FTM_ALL: this window's responders in this node's order
_Static_assert(sizeof s_order_ch == MAX_NODES, "s_order_ch: one per node");
_Static_assert(sizeof s_order_first == MAX_NODES && sizeof s_order_due == 2 * MAX_NODES, "FTM_XCH 8: one per node");
static int s_order_n, s_oi;          // how many, and the one being ranged now



// Results from the Wi-Fi event task.
typedef struct {
    uint8_t mac[6];
    uint8_t status;
    uint32_t cm;
    uint8_t spread;
    uint32_t rtt_raw, rtt_est;  // ns
    uint8_t frames, valid;
    int8_t rssi;
    bool need_get;  // (crash test) esp_wifi_ftm_get_report() still to call, from the game loop
    uint32_t at;    // local ms the report event came
} res_t;
static res_t s_res[8];
static volatile uint8_t s_res_w, s_res_r;
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;

typedef struct {
    uint16_t a, b, cm;
    uint8_t spread;
    uint32_t at;
} range_t;
static range_t s_rng[RANGES];

static uint32_t ms_now(void) { return (uint32_t)(esp_timer_get_time() / 1000); }
// (crash test, with CONFIG_HEAP_POISONING_COMPREHENSIVE) the whole heap checked at points around each session, so
// the first one that finds it bad says between which two points it went bad. Logged once a restart.
static bool s_heap_bad;
#ifndef HEAP_CHECKS
#define HEAP_CHECKS 0         // (crash test) 1: the heap checks below (they take time: off when timing is tested)
#endif
#ifndef REPORT_WAIT_MS
#define REPORT_WAIT_MS 10     // (crash test) from esp_wifi_ftm_end_session() to Wi-Fi stop at a window's end
#endif
// (overnight 2026-12-15) Instead of fixed waits, each node picks a variant at random each window: the waits before
// and after esp_wifi_ftm_get_report() (10/10 crashed in the first minute, 17:26). REPORT_WAIT_MS stays the wait from
// end_session to Wi-Fi stop.
// Variant 3 (50/get/50, added 22:50) takes 75% of the windows; the other three share the rest as controls.
// Variant 4 (0/get/0): FTM_XCH's single bursts, no waits, in 75% of its windows; 50/get/50 in the rest.
static const uint8_t VAR_MS[5][2] = {{0, 50}, {10, 50}, {50, 10}, {50, 50}, {0, 0}};
static volatile uint8_t s_var;
static void heap_at(const char *where)
{
    if (!HEAP_CHECKS || s_heap_bad) return;
    if (!heap_caps_check_integrity_all(true)) {
        s_heap_bad = true;
        ESP_LOGE(TAG, "heap bad at %s (slot %llu, call #%d to %04X, %ld ms after zero)", where, (unsigned long long)s_slot,
                 s_oi + 1, s_resp, (long)(ms_now() - s_w0));
    }
}
static inline void wr16(uint8_t *p, uint16_t v) { p[0] = v; p[1] = v >> 8; }
static inline uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }

// ---- Wi-Fi ----------------------------------------------------------------------------

static void on_wifi(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (id == WIFI_EVENT_STA_START) {
        // The station sits on FTM_CHANNEL, so a session needs no channel change. (Keeping it on another channel
        // made no difference on hardware: IDF still negotiated a non-ASAP session starting about a second later.)
        esp_err_t err = esp_wifi_set_channel(FTM_XCH ? s_ap_ch : FTM_HOME_CHANNEL, WIFI_SECOND_CHAN_NONE);
        if (err != ESP_OK) ESP_LOGW(TAG, "channel: %s", esp_err_to_name(err));
        s_sta_ev = ms_now();
        s_ready = true;
        if (s_notify) xTaskNotifyGive((TaskHandle_t)s_notify);  // (the call may be waiting for it)
    } else if (id == WIFI_EVENT_AP_STOP) {
        if (FTM_XCH >= 3) ESP_LOGI(TAG, "AP_STOP at %lu ms local", (unsigned long)ms_now());
    } else if (id == WIFI_EVENT_AP_START) {
        if (FTM_XCH >= 3) ESP_LOGI(TAG, "AP_START at %lu ms local", (unsigned long)ms_now());
        s_ap_ev = ms_now();
        s_ap_tsf_us = esp_timer_get_time();
        s_ap_tsf = esp_wifi_get_tsf_time(WIFI_IF_AP);
    } else if (id == WIFI_EVENT_STA_STOP) {
        s_ready = false;
    } else if (id == WIFI_EVENT_FTM_REPORT) {
        const wifi_event_ftm_report_t *e = data;
        heap_at("report event");
        res_t r = {.status = (uint8_t)e->status, .cm = e->dist_est, .spread = 255, .rtt_raw = e->rtt_raw, .rtt_est = e->rtt_est};
        memcpy(r.mac, e->peer_mac, 6);
        // The spread of the round trips (half the range of them, as a distance): how much to trust it.
        static wifi_ftm_report_entry_t ent[32];  // (the event task only)
        uint8_t n = e->ftm_report_num_entries > 32 ? 32 : e->ftm_report_num_entries;
        r.frames = n;
        bool got = false, ev = s_ev_report;
        if (ev) {  // (called with use_get_report_api false: the report is ours, freed here)
            if (n && e->ftm_report_data) {
                memcpy(ent, e->ftm_report_data, n * sizeof ent[0]);
                got = true;
            }
            free(e->ftm_report_data);
        } else {
            r.need_get = true;  // (the game loop calls esp_wifi_ftm_get_report(), after this window's wait: the event
                                // task isn't held up)
        }
        if (got) {
            uint32_t lo = UINT32_MAX, hi = 0;
            int rs = 0;
            for (int k = 0; k < n; k++) {
                if (ent[k].rtt == UINT32_MAX) continue;
                r.valid++;
                rs += ent[k].rssi;
                if (ent[k].rtt < lo) lo = ent[k].rtt;
                if (ent[k].rtt > hi) hi = ent[k].rtt;
            }
            // rtt in ps; one way, half the range: (hi - lo) / 2 / 2 x 0.03 cm/ps, in 5 cm units.
            if (hi >= lo) {
                uint32_t cm = (hi - lo) * 3 / 400;
                r.spread = (uint8_t)(cm / 5 > 254 ? 254 : cm / 5);
            }
            if (r.valid) r.rssi = (int8_t)(rs / r.valid);
        }
        r.at = ms_now();
        taskENTER_CRITICAL(&s_mux);
        if ((uint8_t)(s_res_w - s_res_r) < 8) s_res[s_res_w++ % 8] = r;
        taskEXIT_CRITICAL(&s_mux);
        heap_at("report copied");
        if (s_notify) xTaskNotifyGive((TaskHandle_t)s_notify);  // (the game loop takes it, and the scan goes back on)
    }
}

void ftm_init(void)
{
    if (s_inited) return;
    esp_err_t err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "event loop: %s", esp_err_to_name(err));
        return;
    }
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    err = esp_wifi_init(&cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "wifi init: %s", esp_err_to_name(err));
        return;
    }
    esp_wifi_set_storage(WIFI_STORAGE_RAM);
    {  // (Australia: channels 1-13; IDF's default "01" allows only 1-11. Fixed, not taken from APs heard)
        esp_err_t ce = esp_wifi_set_country_code("AU", false);
        if (ce != ESP_OK) ESP_LOGW(TAG, "country code: %s", esp_err_to_name(ce));
    }
    esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi, NULL);
    s_inited = true;
    ESP_LOGI(TAG, "wifi ready (stopped), FTM on channel %d", FTM_CHANNEL);
}

void ftm_stop(void)
{
    if (!s_inited) return;
    if (s_started) esp_wifi_stop();
    s_started = false;
    s_win = 0;
    esp_event_handler_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi);
    esp_wifi_deinit();
    s_inited = false;
}

void ftm_softap_mac(uint8_t mac[6])
{
    if (esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP) != ESP_OK) memset(mac, 0, 6);
}

// ---- the others ---------------------------------------------------------------------

static peer_t *peer_get(uint16_t id, bool create)
{
    peer_t *free_p = NULL;
    for (int k = 0; k < MAX_NODES; k++) {
        if (s_peer[k].used && s_peer[k].id == id) return &s_peer[k];
        if (!s_peer[k].used && !free_p) free_p = &s_peer[k];
    }
    if (!create || !free_p) return NULL;
    memset(free_p, 0, sizeof *free_p);
    free_p->used = true;
    free_p->id = id;
    return free_p;
}

void ftm_peer_place(uint16_t id, uint8_t mode, uint8_t flags, const uint8_t mac[6])
{
    peer_t *p = peer_get(id, true);
    if (!p) return;
    p->place = true;
    p->mode = mode;
    p->flags = flags;
    memcpy(p->mac, mac, 6);
}

void ftm_peer_power(uint16_t id, bool on)
{
    peer_t *p = peer_get(id, true);
    if (p) p->off = !on;
}

void ftm_self_mode(uint8_t mode) { s_self_mode = mode; }

void ftm_peer_links(uint16_t id, const uint16_t *ids, int n)
{
    peer_t *p = peer_get(id, true);
    if (!p) return;
    p->nn = (uint8_t)(n > NB_MAX ? NB_MAX : n);
    memcpy(p->nb, ids, p->nn * sizeof ids[0]);
}

// In the network now, as every node can tell from the same events: another node that isn't off lists it
// among its links. (A node from an old log that nobody links to any more is left out.)
static bool linked_by_other(uint16_t id)
{
    for (int k = 0; k < MAX_NODES; k++) {
        const peer_t *y = &s_peer[k];
        if (!y->used || y->off || y->id == id) continue;
        for (int j = 0; j < y->nn; j++)
            if (y->nb[j] == id) return true;
    }
    return false;
}

void ftm_tx_power(uint8_t qdbm) { s_tx_qdbm = qdbm; }

void ftm_config(bool on)
{
    if (on != s_on) ESP_LOGI(TAG, "ranging %s", on ? "on" : "off");
    s_on = on;
}

bool ftm_enabled(void) { return s_on; }

// ---- ranges kept ----------------------------------------------------------------------

static void range_put(uint16_t a, uint16_t b, uint16_t cm, uint8_t spread)
{
    range_t *r = NULL, *old = &s_rng[0];
    for (int k = 0; k < RANGES && !r; k++) {
        if (s_rng[k].a == a && s_rng[k].b == b) r = &s_rng[k];
        else if ((int32_t)(s_rng[k].at - old->at) < 0 || !s_rng[k].a) old = &s_rng[k];
    }
    if (!r) r = old;
    r->a = a, r->b = b, r->cm = cm, r->spread = spread, r->at = ms_now() | 1;
}

void ftm_take(const uint8_t *item, uint8_t n)
{
    if (n < SCAN_ITEM_HDR || SCAN_ITEM_KIND(item) != SCAN_KIND_RANGES) return;
    uint16_t from = rd16(item + 1);
    for (const uint8_t *p = item + SCAN_ITEM_HDR; p + 5 <= item + n; p += 5) range_put(from, rd16(p), rd16(p + 2), p[4]);
}

int ftm_ranges(int *pos, uint8_t *out, int max)
{
    int got = 0;
    uint32_t now = ms_now();
    for (; *pos < RANGES && got < max; (*pos)++) {
        const range_t *r = &s_rng[*pos];
        if (!r->a) continue;
        uint8_t *p = out + got * 9;
        uint32_t age = (now - r->at) / 1000;
        wr16(p, r->a);
        wr16(p + 2, r->b);
        wr16(p + 4, r->cm);
        p[6] = r->spread;
        wr16(p + 7, (uint16_t)(age > 65535 ? 65535 : age));
        got++;
    }
    return got;
}

// ---- the schedule ------------------------------------------------------------------------

// Every node whose place event says it can range, not known to be off, and that another node lists among its links
// (and this node, if ranging is on here), in id order.
static int node_list(uint16_t *ids)
{
    int n = 0;
    for (int k = 0; k < MAX_NODES; k++) {
        const peer_t *p = &s_peer[k];
        if (!p->used || !p->place || !(p->flags & PLACE_FTM) || p->id == s_me) continue;
        if (p->off || !linked_by_other(p->id)) continue;
        if (n < MAX_NODES - 1) ids[n++] = p->id;
    }
    if (s_on) ids[n++] = s_me;  // (this node from what it knows of itself, not from its events)
    for (int a = 1; a < n; a++)
        for (int b = a; b > 0 && ids[b - 1] > ids[b]; b--) {
            uint16_t t = ids[b];
            ids[b] = ids[b - 1];
            ids[b - 1] = t;
        }
    return n;
}

// A window with n nodes (n - 1 initiators): WIN_BASE_MS + WIN_EACH_MS each, in whole scan-log seconds.
static int64_t window_ms(int n)
{
    int64_t w = WIN_BASE_MS + (int64_t)(n > 1 ? n - 1 : 0) * WIN_EACH_MS;
    return (w + SLOG_SEC_MS - 1) / SLOG_SEC_MS * SLOG_SEC_MS;
}

// Slot s's responder: fixed and mobile nodes in turn (even slots the next fixed one, odd the next mobile one), each
// kind in id order, round and round; with only one kind, just those.
static uint16_t responder_of(uint64_t s, const uint16_t *ids, int n)
{
    uint16_t mob[MAX_NODES], fix[MAX_NODES];
    int nm = 0, nf = 0;
    for (int k = 0; k < n; k++) {
        const peer_t *p = peer_get(ids[k], false);
        uint8_t mode = ids[k] == s_me ? s_self_mode : p ? p->mode : PLACE_FREE;
        if (mode == PLACE_MOBILE) mob[nm++] = ids[k];
        else fix[nf++] = ids[k];
    }
    if (nm && nf) return s & 1 ? mob[(s / 2) % nm] : fix[(s / 2) % nf];
    return nf ? fix[s % nf] : mob[s % nm];
}

static void wifi_start_as(bool ap, bool sta)
{
    s_ready = false;
    s_sta_ev = s_ap_ev = 0;
    esp_wifi_set_mode(ap && sta ? WIFI_MODE_APSTA : ap ? WIFI_MODE_AP : WIFI_MODE_STA);
    if (ap) {
        wifi_config_t c = {0};
        int n = snprintf((char *)c.ap.ssid, sizeof c.ap.ssid, "btn-%04X", s_me);
        c.ap.ssid_len = (uint8_t)n;
        c.ap.channel = FTM_XCH ? s_ap_ch : FTM_CHANNEL;
        c.ap.authmode = WIFI_AUTH_OPEN;
        c.ap.ssid_hidden = 1;
        c.ap.max_connection = 1;
        c.ap.beacon_interval = BEACON_TU;
        c.ap.ftm_responder = true;
        esp_err_t err = esp_wifi_set_config(WIFI_IF_AP, &c);
        if (err != ESP_OK) ESP_LOGW(TAG, "ap config: %s", esp_err_to_name(err));
    }
    if (FTM_XCH) esp_rom_delay_us(esp_random() % 1000);  // (sub-ms: starts on ms ticks could line up exactly)
    int64_t t = esp_timer_get_time();
    esp_err_t err = esp_wifi_start();
    s_start_took = (int32_t)((esp_timer_get_time() - t) / 1000);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "wifi start: %s", esp_err_to_name(err));
        return;
    }
    // The setting (default 9 dBm; Wi-Fi's own default is about +20 dBm): lower overloads a close receiver less (a
    // pile when calibrating). In 0.25 dBm units; it applies to the station and the AP alike.
    err = esp_wifi_set_max_tx_power((int8_t)s_tx_qdbm);
    if (err != ESP_OK) ESP_LOGW(TAG, "wifi power: %s", esp_err_to_name(err));
    s_started = true;
}

static int32_t wifi_stop_ms(void)
{
    if (!s_started) return -1;
    int64_t t = esp_timer_get_time();
    esp_wifi_stop();
    s_started = false;
    s_ready = false;
    return (int32_t)((esp_timer_get_time() - t) / 1000);
}

static void hold_scan(bool on)
{
    if (on == s_hold) return;
    s_hold = on;
    ble_scan_hold(on);
}

static int32_t since_w0(uint32_t local) { return local ? (int32_t)(local - s_w0) : -1; }

static void win_start(int64_t zero, int64_t net, uint64_t slot, int n, const uint16_t *ids)
{
    s_win = s_last_win = zero;
    s_win_end = zero + window_ms(n);
    s_slot = slot;
    s_w0 = ms_now() - (uint32_t)(net - zero);  // (zero, on the local clock)
    s_call_ms = FTM_SWEEP ? SWEEP_CALL_MS[(slot / 5) % 4] : FTM_CALL_MS;
    s_code = (uint8_t)(3 | (FTM_SWEEP ? (slot / 5) % 4 : 0) << 2);  // (slog_ftm_t.test: a slot, and the sweep's step)
    s_call_at = s_res_at = -1;
    s_res_status = 0xFF;
    hold_scan(true);
    if (FTM_ALL) {
        s_order_n = 0;
        bool resp = false;
        for (int k = 0; k < n; k++)
            if (ids[k] == s_me) resp = FTM_SPLIT && (k + slot) % 2 == 0;
        int bits = 1;
        while ((1 << bits) < n) bits++;
        int bit = (int)(slot % (uint64_t)bits);
        int flip = (int)((slot / (uint64_t)bits) & 1);
#define XCH2_INIT(k) ((((k) >> bit) & 1) ^ flip)  // (FTM_XCH 2: 1 for an initiator this window)
        for (int k = 0; k < n; k++)
            if (ids[k] == s_me) s_ap_ch = FTM_XCH == 2 ? (XCH2_INIT(k) ? 1 : 11) : XCH_CH[(k + slot) % 3];
        bool init_me = s_ap_ch == 1;
        for (int k = 0; k < n; k++) {
            uint8_t ch = FTM_XCH == 2 ? (XCH2_INIT(k) ? 1 : 11) : XCH_CH[(k + slot) % 3];
            bool want = FTM_XCH == 2 ? init_me && !XCH2_INIT(k) : ch != s_ap_ch;
            if (ids[k] != s_me && (!FTM_SPLIT || (!resp && (k + slot) % 2 == 0)) && (!FTM_XCH || want)) {
                s_order_ch[s_order_n] = ch;
                s_order[s_order_n++] = ids[k];
            }
        }
        int my_i = 0;  // (FTM_XCH 2: this node's place among this window's initiators)
        for (int k = 0; k < n && ids[k] != s_me; k++)
            if (FTM_XCH == 2 && XCH2_INIT(k)) my_i++;
        if (FTM_XCH == 2 && s_order_n) {  // (initiator i starts at responder i and steps on: no two call the same
            uint16_t o[MAX_NODES];        //  responder at once, sessions taking about the same time)
            uint8_t oc[MAX_NODES];
            for (int k = 0; k < s_order_n; k++) {
                o[k] = s_order[(k + my_i) % s_order_n];
                oc[k] = s_order_ch[(k + my_i) % s_order_n];
            }
            memcpy(s_order, o, sizeof o[0] * s_order_n);
            memcpy(s_order_ch, oc, s_order_n);
        }
        for (int k = s_order_n - 1; FTM_XCH != 2 && k > 0; k--) {  // (a random order, this node's own)
            int j = (int)(esp_random() % (uint32_t)(k + 1));
            uint16_t t = s_order[k];
            s_order[k] = s_order[j];
            s_order[j] = t;
            uint8_t c = s_order_ch[k];
            s_order_ch[k] = s_order_ch[j];
            s_order_ch[j] = c;
        }
        if (FTM_XCH == 3) {
            int me_k = 0;
            for (int k = 0; k < n; k++)
                if (ids[k] == s_me) me_k = k;
            int bits3 = 1;
            while ((1 << bits3) < n) bits3++;
            int t = XCH3_FIRST_MS;
            s_order_n = 0;
            s_recolor_n = s_recolor_i = 0;
            for (int p = 0; p < bits3 && p < 32; p++) {
                uint8_t L[MAX_NODES], D[MAX_NODES], nl = 0, nd = 0;
                int li = -1, di = -1;
                for (int k = 0; k < n; k++) {
                    if ((k >> p) & 1) {
                        if (k == me_k) di = nd;
                        D[nd++] = (uint8_t)k;
                    } else {
                        if (k == me_k) li = nl;
                        L[nl++] = (uint8_t)k;
                    }
                }
                uint8_t my_ch = li >= 0 ? 1 : 11;
                if (p == 0) s_ap_ch = my_ch;
                else {
                    s_recolor_at[s_recolor_n] = (int16_t)(t - XCH3_RECOLOR_MS);
                    s_recolor_ch[s_recolor_n++] = my_ch;
                }
                for (int d = 0; d < nd; d++, t += XCH3_STEP_MS)
                    if (li >= 0 && s_order_n < 32) {
                        s_order_ch[s_order_n] = 11;
                        s_order_at[s_order_n] = (int16_t)t;
                        s_order[s_order_n++] = ids[D[(li + d) % nd]];
                    }
                for (int d = 0; d < nl; d++, t += XCH3_STEP_MS)
                    if (di >= 0 && s_order_n < 32) {
                        s_order_ch[s_order_n] = 1;
                        s_order_at[s_order_n] = (int16_t)t;
                        s_order[s_order_n++] = ids[L[(di + d) % nl]];
                    }
                t += XCH3_RECOLOR_MS;
            }
        }
        if (FTM_XCH == 4) {
            int me_k = 0;
            for (int k = 0; k < n; k++)
                if (ids[k] == s_me) me_k = k;
            s_xch4_m = (uint8_t)(1 + slot % 3);
            if (s_xch4_m > n - 1) s_xch4_m = (uint8_t)(n - 1);
            s_order_n = 0;
            s_recolor_n = s_recolor_i = 0;
            for (int k = 0; k < n && k < 32; k++) {
                int t = XCH4_FIRST_MS + k * XCH4_STEP_MS;
                uint8_t ch = me_k == k ? 11 : 1;
                if (k == 0) s_ap_ch = ch;
                else {
                    s_recolor_at[s_recolor_n] = (int16_t)t;
                    s_recolor_ch[s_recolor_n++] = ch;
                }
                int d = (me_k - k + n) % n;  // (this node is d after the step's responder)
                if (d >= 1 && d <= s_xch4_m && s_order_n < 32) {
                    s_order_ch[s_order_n] = 11;
                    s_order_at[s_order_n] = (int16_t)(t + XCH4_CALL_MS + (int)(esp_random() % XCH4_JIT_MS));
                    s_order[s_order_n++] = ids[k];
                }
            }
        }
        if (FTM_XCH == 5 || FTM_XCH == 6) {
            int me_k = 0;
            for (int k = 0; k < n; k++)
                if (ids[k] == s_me) me_k = k;
            int m = n + (n & 1);  // (odd n: a dummy node m-1; its partner sits the round out)
            s_xch5_park = XCH5_PARK[slot & 1];
            s_xch5_round = XCH5_ROUND_MS[(slot >> 1) & 1];
            if (FTM_XCH == 6) {
                s_xch6_chans = 1;
                s_xch6_stag = 0;
                s_xch6_skip = (uint8_t)(slot % 2);
                s_deadline = XCH6_DEADLINE_MS[(slot / 2) % 2];
                s_xch5_park = XCH6_PARK;
                s_xch5_round = XCH6_ROUND_MS;
            }
            uint8_t my_home = FTM_XCH == 6 ? xch6_home(me_k, n) : XCH5_HOME;
            s_xch6_home = my_home;
            s_order_n = 0;
            s_recolor_n = s_recolor_i = 0;
            uint8_t cur = my_home, first = my_home;
            for (int pass = 0; pass < 2; pass++)
                for (int r = 0; r < m - 1; r++) {
                    int t = XCH5_FIRST_MS + (pass * (m - 1) + r) * s_xch5_round;
                    int partner = -1, place = 0;
                    bool init = false;
                    for (int i = 0; i < m / 2; i++) {
                        int a = i == 0 ? m - 1 : (r + i) % (m - 1);
                        int b = i == 0 ? r : (r - i + (m - 1)) % (m - 1);
                        if (a == me_k || b == me_k) {
                            partner = a == me_k ? b : a;
                            init = (a == me_k) ^ (pass == 1);
                            place = i;
                        }
                    }
                    if (partner >= n) partner = -1;
                    uint8_t ch = partner >= 0 && init && !(FTM_XCH == 6 && s_xch6_chans) ? s_xch5_park : my_home;
                    if (pass == 0 && r == 0) cur = first = ch;
                    else if (ch != cur && s_recolor_n < 32) {
                        s_recolor_at[s_recolor_n] = (int16_t)t;
                        s_recolor_ch[s_recolor_n++] = ch;
                        cur = ch;
                    }
                    if (partner >= 0 && init && s_order_n < 32) {
                        s_order_ch[s_order_n] = FTM_XCH == 6 ? xch6_home(partner, n) : XCH5_HOME;
                        s_order_at[s_order_n] = (int16_t)(t + XCH5_CALL_MS +
                                                          (FTM_XCH == 6 && s_xch6_stag && (place & 1) ? XCH6_STAGGER_MS : 0));
                        s_order[s_order_n++] = ids[partner];
                    }
                }
            s_ap_ch = first;  // (the first round's colour: from the start)
        }
        if (FTM_XCH == 8) {
            uint16_t pl[MAX_NODES];
            memcpy(pl, ids, sizeof pl[0] * n);
            uint32_t x = (uint32_t)(slot * 2654435761u) ^ 0x9e3779b9u;  // (xorshift from the slot: the same on every node)
            for (int k = n - 1; k > 0; k--) {
                x ^= x << 13;
                x ^= x >> 17;
                x ^= x << 5;
                int j = (int)(x % (uint32_t)(k + 1));
                uint16_t t = pl[k];
                pl[k] = pl[j];
                pl[j] = t;
            }
            int me_k = 0;
            for (int k = 0; k < n; k++)
                if (pl[k] == s_me) me_k = k;
            int m = n + (n & 1);
            s_xch8_mode = 0;  // (lockstep only, 2026-12-17: free-running gave the same ranges a second of ranging at 4
                              //  nodes, fewer a window, and calls over 30 ms early mostly found the target still busy)
            s_xch8_home = xch8_home(me_k, n);
            s_order_n = 0;
            s_recolor_n = s_recolor_i = 0;
            bool prev_init = false;
            int open = 0;  // (this run's first entry)
            for (int st = 0; st < 2 * (m - 1); st++) {
                int pass = st / (m - 1), r = st % (m - 1);
                int t = XCH8_FIRST_MS + st * XCH8_ROUND_MS, partner = -1;
                bool init = false;
                for (int i = 0; i < m / 2; i++) {
                    int a = i == 0 ? m - 1 : (r + i) % (m - 1);
                    int b = i == 0 ? r : (r - i + (m - 1)) % (m - 1);
                    if (a == me_k || b == me_k) {
                        partner = a == me_k ? b : a;
                        init = (a == me_k) ^ (pass == 1);
                    }
                }
                if (partner >= n) partner = -1;
                bool ini = partner >= 0 && init;
                if (ini && s_order_n < MAX_NODES) {
                    if (!prev_init) open = s_order_n;
                    s_order_first[s_order_n] = !prev_init;
                    s_order_ch[s_order_n] = xch8_home(partner, n);
                    s_order_at[s_order_n] = (int16_t)(t + XCH8_CALL_MS);
                    s_order_due[s_order_n] = INT16_MAX;
                    s_order[s_order_n++] = pl[partner];
                }
                if (!ini && partner >= 0)  // (a responding round: the run before it must be done by then)
                    for (int k = open; k < s_order_n; k++)
                        if (s_order_due[k] == INT16_MAX) s_order_due[k] = (int16_t)t;
                if (partner >= 0) prev_init = ini;  // (a bye, odd n: the run goes on through it)
            }
            s_ap_ch = s_xch8_home;
            char perm[MAX_NODES * 5 + 1] = "";
            for (int k = 0; k < n; k++) snprintf(perm + 5 * k, 6, " %04X", pl[k]);
            ESP_LOGI(TAG, "slot %llu free-run (mode %s): places%s; home %u", (unsigned long long)slot,
                     s_xch8_mode == 0 ? "lockstep" : s_xch8_mode == 1 ? "free" : "free, role guard", perm, s_xch8_home);
        }
        if (FTM_XCH == 7) {
            int me_k = 0;
            for (int k = 0; k < n; k++)
                if (ids[k] == s_me) me_k = k;
            int m = n + (n & 1);
            s_xch7_kind = (uint8_t)(slot % 6);
            s_order_n = 0;
            s_recolor_n = s_recolor_i = 0;
            uint8_t cur = XCH7_PARK, first = XCH7_PARK;
            int steps = s_xch7_kind < 4 ? 2 * (m - 1) : n;
            for (int st = 0; st < steps && st < 32; st++) {
                int t, call_at = -1, target = -1;
                uint8_t ch = XCH7_PARK, tch = XCH7_CH;
                if (s_xch7_kind < 4) {
                    int pass = st / (m - 1), r = st % (m - 1);
                    t = XCH7_FIRST_MS + st * XCH7_ROUND_MS;
                    for (int i = 0; i < m / 2; i++) {
                        int a = i == 0 ? m - 1 : (r + i) % (m - 1);
                        int b = i == 0 ? r : (r - i + (m - 1)) % (m - 1);
                        if (a >= n || b >= n || (a != me_k && b != me_k)) continue;
                        int pi = 0;  // (the pair's place among the round's real pairs)
                        for (int j = 0; j < i; j++) {
                            int a2 = j == 0 ? m - 1 : (r + j) % (m - 1), b2 = j == 0 ? r : (r - j + (m - 1)) % (m - 1);
                            if (a2 < n && b2 < n) pi++;
                        }
                        if (pi > 1 || (s_xch7_kind == 0 && pi == 1)) break;  // (alone: only the first pair)
                        int ini = pass == 0 ? a : b, res = pass == 0 ? b : a;
                        tch = (uint8_t)(XCH7_CH + (pi ? XCH7_SEP[s_xch7_kind] : 0));
                        if (res == me_k) ch = tch;
                        else if (ini == me_k) { target = res; call_at = t + XCH7_CALL_MS; }
                    }
                } else {
                    t = XCH7_FIRST_MS + st * XCH7_STEP_MS;
                    int d = (me_k - st + n) % n;
                    if (d == 0) ch = XCH7_CH;
                    else if (d <= 2 && n > 2) {
                        target = st;
                        call_at = t + XCH7_CALL_MS + (int)(esp_random() % XCH7_JIT_MS);
                    }
                }
                if (st == 0) cur = first = ch;
                else if (ch != cur && s_recolor_n < 32) {
                    s_recolor_at[s_recolor_n] = (int16_t)t;
                    s_recolor_ch[s_recolor_n++] = ch;
                    cur = ch;
                }
                if (target >= 0 && s_order_n < 32) {
                    s_order_ch[s_order_n] = tch;
                    s_order_at[s_order_n] = (int16_t)call_at;
                    s_order[s_order_n++] = ids[target];
                }
            }
            s_ap_ch = first;
        }
        s_oi = 0;
        s_resp = s_order_n ? s_order[0] : s_me;
        s_call_ms = ALL_CALL_MS + (int)(esp_random() % (ALL_JITTER_MS + 1));
        if (FTM_XCH >= 3) s_call_ms = s_order_n ? s_order_at[0] : 0;
        { uint32_t x = esp_random() % 12; s_var = FTM_XCH >= 3 ? 4 : FTM_XCH ? (x < 9 ? 4 : 3) : x < 9 ? 3 : (uint8_t)(x - 9); }
        s_mode = ALL_VARIANT >= 0 ? ALL_VARIANT : esp_random() & 1 ? MODE_EVENT : MODE_NOW;
        s_code = (uint8_t)(3 | s_mode << 2 | 0x10);
        char who[MAX_NODES * 5 + 1] = "";
        for (int k = 0; k < s_order_n; k++) snprintf(who + 5 * k, 6, " %04X", s_order[k]);
        if (FTM_XCH >= 3) {
            char sched[32 * 20 + 1] = "";
            int o = 0;
            for (int k = 0; k < s_order_n && o < (int)sizeof sched - 20; k++)
                o += snprintf(sched + o, sizeof sched - o, " %04X@%d/ch%u", s_order[k], s_order_at[k], s_order_ch[k]);
            for (int k = 0; k < s_recolor_n && o < (int)sizeof sched - 20; k++)
                o += snprintf(sched + o, sizeof sched - o, " recolour@%d->ch%u", s_recolor_at[k], s_recolor_ch[k]);
            if (FTM_XCH == 7)
                ESP_LOGI(TAG, "slot %llu schedule (test %s):%s", (unsigned long long)slot,
                         s_xch7_kind == 0 ? "pair alone" : s_xch7_kind == 1 ? "pairs gap 0" : s_xch7_kind == 2 ? "pairs gap 1" :
                         s_xch7_kind == 3 ? "pairs gap 5" : "star jitter 60", o ? sched : " none");
            else if (FTM_XCH == 6)
                ESP_LOGI(TAG, "slot %llu schedule (channels %s, stagger %d ms, skip %s, deadline %d ms; home %u, park %u):%s",
                         (unsigned long long)slot, s_xch6_chans == 0 ? "all 1" : "planned",
                         s_xch6_stag ? XCH6_STAGGER_MS : 0, s_xch6_skip ? "on" : "off", s_deadline, s_xch6_home, s_xch6_chans ? s_xch6_home : s_xch5_park,
                         o ? sched : " none");
            else if (FTM_XCH == 5)
                ESP_LOGI(TAG, "slot %llu schedule (park channel %u, rounds of %d ms):%s", (unsigned long long)slot,
                         s_xch5_park, s_xch5_round, o ? sched : " none");
            else if (FTM_XCH == 4)
                ESP_LOGI(TAG, "slot %llu schedule (%u at once):%s", (unsigned long long)slot, s_xch4_m, o ? sched : " none");
            else
                ESP_LOGI(TAG, "slot %llu schedule:%s", (unsigned long long)slot, o ? sched : " none");
        }
        ESP_LOGI(TAG, "slot %llu at net %lld: all at once%s, variant %u (%u/get/%u ms), AP channel %u, first call at %d ms; order:%s",
                 (unsigned long long)slot, (long long)zero, !FTM_SPLIT ? "" : resp ? " (responder only)" : " (initiator only)",
                 s_var, VAR_MS[s_var][0], VAR_MS[s_var][1], s_ap_ch, s_call_ms,
                 s_order_n ? who : " none");
        if (FTM_SPLIT) wifi_start_as(resp, !resp);
        else wifi_start_as(true, true);
        s_sess = s_order_n ? SESS_WAIT : SESS_NONE;
        return;
    }
    wifi_start_as(s_resp == s_me, s_resp != s_me);
    s_sess = s_resp == s_me ? SESS_NONE : SESS_WAIT;
}

// FTM_ALL: one session's line, and on to the next responder (at once) while the window lasts.
static void all_next(bool cut)
{
    ESP_LOGI(TAG, "slot %llu all: #%d range to %04X: mode %u, called at %ld ms, result at %ld ms (%s%d)",
             (unsigned long long)s_slot, s_oi + 1, s_resp, s_mode, (long)s_call_at, (long)s_res_at,
             cut ? "cut off, " : "status ", cut ? 0 : s_res_status);
    bool bad = s_res_status != FTM_STATUS_SUCCESS;  // (no result: ended at the deadline, failed, or no report)
    if (FTM_XCH == 8 && s_ap_ch != s_xch8_home) {  // (parked for a target on its home channel: back home)
        wifi_config_t c;
        esp_wifi_get_config(WIFI_IF_AP, &c);
        c.ap.channel = s_xch8_home;
        esp_err_t e = esp_wifi_set_config(WIFI_IF_AP, &c);
        ESP_LOGI(TAG, "slot %llu back home to channel %u (%s)", (unsigned long long)s_slot, s_xch8_home, esp_err_to_name(e));
        s_ap_ch = s_xch8_home;
    }
    s_call_at = s_res_at = -1;
    s_res_status = 0xFF;
    s_ended_at = -1;
    if (++s_oi < s_order_n && !cut) {
        s_resp = s_order[s_oi];
        s_mode = ALL_VARIANT >= 0 ? ALL_VARIANT : (uint8_t)(esp_random() % 3);
        s_code = (uint8_t)(3 | s_mode << 2 | 0x10 | (s_oi & 7) << 5);
        s_call_ms = FTM_XCH >= 3 ? s_order_at[s_oi] : since_w0(ms_now()) + VAR_MS[s_var][1];  // (the wait after the get: this window's variant)
        if (FTM_XCH == 8 && s_xch8_mode && !s_order_first[s_oi]) s_call_ms = since_w0(ms_now());  // (free-running: at once)
        if (FTM_XCH == 8 && s_xch8_mode && s_order_first[s_oi] && s_call_ms < since_w0(ms_now())) s_call_ms = since_w0(ms_now());
        if (FTM_XCH && bad && s_call_ms < since_w0(ms_now()) + BAD_WAIT_MS) s_call_ms = since_w0(ms_now()) + BAD_WAIT_MS;
        s_sess = SESS_WAIT;
    } else {
        s_sess = SESS_NONE;
    }
}

// FTM_XCH 3: end a session past its deadline; change colour on time.
static void xch3_tick(int64_t net_ms)
{
    if (s_sess == SESS_RUNNING && s_call_at >= 0 && s_ended_at < 0 && net_ms >= s_win + s_call_at + s_deadline) {
        esp_wifi_ftm_end_session();
        s_ended_at = (int32_t)(net_ms - s_win);
        ESP_LOGI(TAG, "slot %llu all: #%d to %04X ended at its deadline (%d ms after the call)", (unsigned long long)s_slot,
                 s_oi + 1, s_resp, (int)(net_ms - s_win - s_call_at));
    }
    if (s_sess == SESS_RUNNING && s_ended_at >= 0 && net_ms >= s_win + s_ended_at + XCH3_ENDED_MS) {
        ESP_LOGW(TAG, "slot %llu all: #%d to %04X: no report %d ms after ending it", (unsigned long long)s_slot, s_oi + 1,
                 s_resp, XCH3_ENDED_MS);
        all_next(false);
    }
    if (FTM_XCH >= 5 && s_sess == SESS_RUNNING) return;  // (a colour change waits for the session's report)
    if (s_recolor_i < s_recolor_n && net_ms >= s_win + s_recolor_at[s_recolor_i]) {
        uint8_t ch = s_recolor_ch[s_recolor_i++];
        if (s_sess == SESS_RUNNING) {
            esp_wifi_ftm_end_session();
            ESP_LOGW(TAG, "slot %llu: a session still running at the colour change, ended", (unsigned long long)s_slot);
            all_next(false);
        }
        uint8_t was = 0;
        wifi_second_chan_t sec;
        esp_wifi_get_channel(&was, &sec);
        int64_t t0 = esp_timer_get_time();
        esp_err_t err = ESP_OK;
        if (ch != s_ap_ch) {
            wifi_config_t c;
            esp_wifi_get_config(WIFI_IF_AP, &c);
            c.ap.channel = ch;
            err = esp_wifi_set_config(WIFI_IF_AP, &c);
        }
        int64_t t1 = esp_timer_get_time();
        uint8_t now_ch = 0;
        esp_wifi_get_channel(&now_ch, &sec);
        ESP_LOGI(TAG, "slot %llu colour change at %ld ms: channel %u -> %u (%s), set_config took %lld us, channel now %u",
                 (unsigned long long)s_slot, (long)since_w0(ms_now()), s_ap_ch, ch, esp_err_to_name(err),
                 (long long)(t1 - t0), now_ch);
        s_ap_ch = ch;
    }
}

static void win_end(void)
{
    if (FTM_ALL) {
        if (s_sess == SESS_RUNNING) {
            esp_wifi_ftm_end_session();
            slog_ftm_t lr = {.peer = s_resp, .status = 0xFE, .cm = 0xFFFF, .spread = 255,
                             .ms = (uint16_t)(ms_now() - s_w0 - (uint32_t)s_call_at), .test = s_code};
            slog_ftm(&lr);
            all_next(true);
            if (REPORT_WAIT_MS) vTaskDelay(pdMS_TO_TICKS(REPORT_WAIT_MS));  // (before Wi-Fi stops)
        }
        int done = s_oi;
        heap_at("before stop");
        int32_t stop = wifi_stop_ms();
        heap_at("after stop");
        hold_scan(false);
        ESP_LOGI(TAG, "slot %llu AP TSF %lld us at esp_timer %lld us", (unsigned long long)s_slot, (long long)s_ap_tsf,
                 (long long)s_ap_tsf_us);
        ESP_LOGI(TAG, "slot %llu at net %lld: all at once, %d of %d tried; esp_wifi_start() took %ld ms, AP_START at %ld ms, "
                 "STA_START at %ld ms; stopped at %ld ms, esp_wifi_stop() took %ld ms", (unsigned long long)s_slot,
                 (long long)s_win, done, s_order_n, (long)s_start_took, (long)since_w0(s_ap_ev), (long)since_w0(s_sta_ev),
                 (long)since_w0(ms_now()), (long)stop);
        s_win = 0;
        s_sess = SESS_NONE;
        return;
    }
    if (s_sess == SESS_RUNNING) {
        esp_wifi_ftm_end_session();
        slog_ftm_t lr = {.peer = s_resp, .status = 0xFE, .cm = 0xFFFF, .spread = 255,
                         .ms = (uint16_t)(ms_now() - s_w0 - (uint32_t)s_call_at), .test = s_code};
        slog_ftm(&lr);
    }
    int32_t stop = wifi_stop_ms();
    hold_scan(false);
    // One line a window: on this node's clock, from zero (-1: didn't happen).
    if (s_resp == s_me)
        ESP_LOGI(TAG, "slot %llu at net %lld: responder; esp_wifi_start() took %ld ms, AP_START at %ld ms; stopped at "
                 "%ld ms, esp_wifi_stop() took %ld ms", (unsigned long long)s_slot, (long long)s_win, (long)s_start_took,
                 (long)since_w0(s_ap_ev), (long)since_w0(ms_now()), (long)stop);
    else
        ESP_LOGI(TAG, "slot %llu at net %lld: range to %04X; esp_wifi_start() took %ld ms, STA_START at %ld ms, called "
                 "at %ld ms (planned %d), result at %ld ms (%s%d); stopped at %ld ms, esp_wifi_stop() took %ld ms",
                 (unsigned long long)s_slot, (long long)s_win, s_resp, (long)s_start_took, (long)since_w0(s_sta_ev),
                 (long)s_call_at, s_call_ms, (long)s_res_at, s_sess == SESS_RUNNING ? "cut off, " : "status ",
                 s_sess == SESS_RUNNING ? 0 : s_res_status, (long)since_w0(ms_now()), (long)stop);
    s_win = 0;
    s_sess = SESS_NONE;
}

static void call(void)
{
    if (FTM_XCH == 8 && s_xch8_mode == 2 && since_w0(ms_now()) + XCH8_NEED_MS > s_order_due[s_oi]) {
        ESP_LOGI(TAG, "slot %llu all: #%d to %04X skipped: at %ld ms, it couldn't be done by %d ms (responding then)",
                 (unsigned long long)s_slot, s_oi + 1, s_order[s_oi], (long)since_w0(ms_now()), s_order_due[s_oi]);
        if (++s_oi < s_order_n) {
            s_resp = s_order[s_oi];
            s_call_ms = s_order_first[s_oi] && s_order_at[s_oi] > since_w0(ms_now()) ? s_order_at[s_oi] : since_w0(ms_now());
            s_sess = SESS_WAIT;
        } else s_sess = SESS_NONE;
        return;
    }
    if (FTM_XCH == 8 && s_order_ch[s_oi] == s_ap_ch) {  // (above 13 nodes: the target shares this node's home)
        wifi_config_t c;
        esp_wifi_get_config(WIFI_IF_AP, &c);
        c.ap.channel = (uint8_t)((s_order_ch[s_oi] + 5) % 13 + 1);
        esp_err_t e = esp_wifi_set_config(WIFI_IF_AP, &c);
        ESP_LOGI(TAG, "slot %llu parked on channel %u for %04X on %u (%s)", (unsigned long long)s_slot, c.ap.channel,
                 s_order[s_oi], s_order_ch[s_oi], esp_err_to_name(e));
        s_ap_ch = c.ap.channel;
        s_call_ms = since_w0(ms_now()) + 3;  // (the move takes about 2 ms)
        return;  // (still waiting: called on a later pass)
    }
    if (FTM_XCH == 6 && s_xch6_skip && since_w0(ms_now()) - s_order_at[s_oi] > XCH6_SKIP_MS) {
        ESP_LOGI(TAG, "slot %llu all: #%d to %04X skipped, %ld ms past its planned %d ms", (unsigned long long)s_slot,
                 s_oi + 1, s_order[s_oi], (long)(since_w0(ms_now()) - s_order_at[s_oi]), s_order_at[s_oi]);
        while (++s_oi < s_order_n && since_w0(ms_now()) - s_order_at[s_oi] > XCH6_SKIP_MS)
            ESP_LOGI(TAG, "slot %llu all: #%d to %04X skipped, %ld ms past its planned %d ms", (unsigned long long)s_slot,
                     s_oi + 1, s_order[s_oi], (long)(since_w0(ms_now()) - s_order_at[s_oi]), s_order_at[s_oi]);
        if (s_oi < s_order_n) {
            s_resp = s_order[s_oi];
            s_call_ms = s_order_at[s_oi];
            s_sess = SESS_WAIT;
        } else s_sess = SESS_NONE;
        return;
    }
    s_sess = SESS_DONE;
    const peer_t *p = peer_get(s_resp, false);
    if (!p) {
        if (FTM_ALL) all_next(false);
        return;
    }
    s_frm = FTM_XCH ? XCH_FRM[esp_random() % 3] : FRM_COUNT;
    wifi_ftm_initiator_cfg_t c = {.channel = FTM_XCH ? s_order_ch[s_oi] : FTM_CHANNEL, .frm_count = s_frm, .burst_period = 0,
                                  .use_get_report_api = !(FTM_ALL && s_mode == MODE_EVENT)};
    s_ev_report = !c.use_get_report_api;
    if (FTM_ALL)  // (before: a crash at the call shows it)
        ESP_LOGI(TAG, "call #%d to %04X, mode %u, channel %u, frm_count %u", s_oi + 1, s_resp, s_mode, c.channel, c.frm_count);
    memcpy(c.resp_mac, p->mac, 6);
    heap_at("before call");
    if (FTM_XCH) esp_rom_delay_us(esp_random() % 1000);  // (sub-ms: calls on ms ticks could line up exactly)
    esp_err_t err = esp_wifi_ftm_initiate_session(&c);
    heap_at("after call");
    s_call_at = since_w0(ms_now());
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "range to %04X: start: %s", s_resp, esp_err_to_name(err));
        if (FTM_ALL) all_next(false);  // (on to the next)
    } else s_sess = SESS_RUNNING;
}

static uint16_t peer_of_mac(const uint8_t mac[6])
{
    for (int k = 0; k < MAX_NODES; k++)
        if (s_peer[k].used && memcmp(s_peer[k].mac, mac, 6) == 0) return s_peer[k].id;
    return 0;
}

// Results in, out as one range item (and kept).
// (crash test) a report waiting for its get: the local ms it's due (0: none)
static uint32_t s_get_due;

// The report's readings, read from the game loop (esp_wifi_ftm_get_report(), which frees IDF's copy).
static void get_report_now(res_t *r)
{
    static wifi_ftm_report_entry_t ent[32];  // (the game loop only)
    uint8_t n = r->frames;
    r->need_get = false;
    if (!n) {
        esp_wifi_ftm_get_report(NULL, 0);  // (frees it)
        return;
    }
    if (esp_wifi_ftm_get_report(ent, n) != ESP_OK) return;
    uint32_t lo = UINT32_MAX, hi = 0;
    int rs = 0;
    for (int k = 0; k < n; k++) {
        if (ent[k].rtt == UINT32_MAX) continue;
        r->valid++;
        rs += ent[k].rssi;
        if (ent[k].rtt < lo) lo = ent[k].rtt;
        if (ent[k].rtt > hi) hi = ent[k].rtt;
    }
    if (hi >= lo) {  // (as in the event handler: half the range of the round trips, in 5 cm units)
        uint32_t cm = (hi - lo) * 3 / 400;
        r->spread = (uint8_t)(cm / 5 > 254 ? 254 : cm / 5);
    }
    if (r->valid) r->rssi = (int8_t)(rs / r->valid);
}

// force: get any report now, whatever its wait (the window is ending).
static void drain(int64_t net_ms, scan_emit_fn emit, bool force)
{
    uint8_t b[SCAN_ITEM_MAX];
    int n = SCAN_ITEM_HDR;
    s_get_due = 0;
    while (s_res_r != s_res_w && n + 5 <= SCAN_ITEM_MAX) {
        res_t r;
        taskENTER_CRITICAL(&s_mux);
        r = s_res[s_res_r % 8];
        taskEXIT_CRITICAL(&s_mux);
        if (r.need_get) {
            uint32_t due = r.at + VAR_MS[s_var][0];
            if (!force && (int32_t)(ms_now() - due) < 0) {
                s_get_due = due;  // (ftm_wake_in wakes the loop then)
                break;
            }
            get_report_now(&r);
        }
        s_res_r++;
        uint16_t peer = peer_of_mac(r.mac);
        uint32_t took = 0;
        uint8_t code = s_code;
        if (s_win && s_sess == SESS_RUNNING && peer == s_resp) {
            s_res_at = since_w0(ms_now());
            s_res_status = r.status;
            took = (uint32_t)(s_res_at - s_call_at);
            s_sess = SESS_DONE;
            if (FTM_ALL) all_next(false);  // (code: this result's own place in the order, read before)
        }
        if (!peer) continue;
        slog_ftm_t lr = {.peer = peer, .status = r.status, .cm = (uint16_t)(r.cm > 0xFFFF ? 0xFFFF : r.cm),
                         .rtt_raw = (uint16_t)(r.rtt_raw > 0xFFFF ? 0xFFFF : r.rtt_raw),
                         .rtt_est = (uint16_t)(r.rtt_est > 0xFFFF ? 0xFFFF : r.rtt_est), .frames = r.frames,
                         .valid = r.valid, .rssi = r.rssi, .spread = r.spread, .ms = (uint16_t)(took > 0xFFFF ? 0xFFFF : took),
                         .test = code};
        slog_ftm(&lr);
        uint16_t cm = r.status == FTM_STATUS_SUCCESS ? (uint16_t)(r.cm > 0xFFFE ? 0xFFFE : r.cm) : 0xFFFF;
        if (cm == 0xFFFF) ESP_LOGI(TAG, "range to %04X: failed (%d)", peer, r.status);
        else ESP_LOGI(TAG, "range to %04X: %u cm (spread %u cm), %u of %u readings valid", peer, cm, r.spread * 5u, r.valid, r.frames);
        range_put(s_me, peer, cm, r.spread);
        wr16(b + n, peer);
        wr16(b + n + 2, cm);
        b[n + 4] = r.spread;
        n += 5;
    }
    if (n == SCAN_ITEM_HDR || !emit) return;
    b[0] = (uint8_t)(n - 1);
    wr16(b + 1, s_me);
    b[3] = scan_seq();
    wr16(b + 4, (uint16_t)(net_ms / 100));
    b[6] = SCAN_KIND_RANGES << 5;
    emit(b, (uint8_t)n);
}

void ftm_set_notify_task(void *task) { s_notify = task; }

// (diagnostics for a slot sat out: when the game loop last asked, and what it was told, on network time)
static int64_t s_asked_at = -1, s_asked_for = -1, s_ticked_at = -1;

int32_t ftm_wake_in(int64_t net_ms)
{
    if (!s_inited || !s_on || !s_period) return -1;
    s_asked_at = net_ms;
    int64_t t;
    if (!s_win) {
        // The next zero, or now if this slot's hasn't been taken yet: the clock can pass zero between the pass
        // that looked and this question (the loop then slept a whole slot, until a BLE frame woke it, and sat out).
        t = (net_ms / s_period) * s_period;
        if (t == s_last_win || net_ms - t >= START_LATE_MS) t += s_period;
    } else if (s_sess == SESS_WAIT && (net_ms < s_win + s_call_ms || s_ready)) {
        t = s_win + s_call_ms;  // (past it and ready: now; not ready: STA_START wakes the loop)
    } else {
        t = s_win_end;
    }
    if (FTM_XCH >= 3 && s_win) {
        if (s_sess == SESS_RUNNING && s_call_at >= 0) {
            int64_t d = s_ended_at >= 0 ? s_win + s_ended_at + XCH3_ENDED_MS : s_win + s_call_at + s_deadline;
            if (d < t) t = d;
        }
        if (s_recolor_i < s_recolor_n && s_win + s_recolor_at[s_recolor_i] < t && !(FTM_XCH >= 5 && s_sess == SESS_RUNNING))
            t = s_win + s_recolor_at[s_recolor_i];
    }
    if (s_get_due) {
        int64_t g = net_ms + (int32_t)(s_get_due - ms_now());
        if (g < t) t = g;
    }
    int64_t d = t - net_ms;
    s_asked_for = t;
    return d < 1 ? 1 : d > INT32_MAX ? INT32_MAX : (int32_t)d;
}

void ftm_tick(uint32_t now, int64_t net_ms, uint16_t me, bool allowed, scan_emit_fn emit)
{
    (void)now;
    s_me = me;
    if (!s_inited || !s_on || !allowed || !me || net_ms < 0) {
        if (s_win) win_end();
        if (s_started) {
            ESP_LOGI(TAG, "ranging stopped");
            wifi_stop_ms();
        }
        hold_scan(false);
        s_period = 0;
        return;
    }
    drain(net_ms, emit, s_win && net_ms >= s_win_end);  // (a report still waiting for its get: got now if the window ends)
    if (s_win && net_ms >= s_win_end) win_end();
    uint16_t ids[MAX_NODES];
    int n = node_list(ids);
    uint16_t sum = (uint16_t)n;
    for (int k = 0; k < n; k++) sum = (uint16_t)(sum * 31 + ids[k]);
    s_period = SLOT_LISTEN_MS + window_ms(n);
    if (sum != s_list_sum) {
        s_list_sum = sum;
        char who[MAX_NODES * 5 + 1] = "";
        for (int k = 0; k < n && k < MAX_NODES; k++) snprintf(who + 5 * k, 6, " %04X", ids[k]);
        ESP_LOGI(TAG, "nodes: %d (%s), slots of %lld ms, windows of %lld ms", n, n ? who + 1 : "none",
                 (long long)s_period, (long long)window_ms(n));
    }
    if (!s_win) {
        uint64_t slot = (uint64_t)(net_ms / s_period);
        int64_t zero = (int64_t)slot * s_period;
        bool in = false;
        for (int k = 0; k < n; k++) in |= ids[k] == s_me;
        if (zero != s_last_win && !(in && n >= 2)) s_last_win = zero;  // not in this one (ftm_wake_in: no early wake)
        if (zero != s_last_win && net_ms < zero + window_ms(n)) {
            s_resp = responder_of(slot, ids, n);
            if (net_ms - zero > START_LATE_MS) {
                s_last_win = zero;
                ESP_LOGW(TAG, "slot %llu at net %lld: sat out, %lld ms late (last pass at %lld ms, the loop last asked at %lld ms "
                         "and was told %lld ms; all from zero)", (unsigned long long)slot, (long long)zero,
                         (long long)(net_ms - zero), (long long)(s_ticked_at - zero), (long long)(s_asked_at - zero),
                         (long long)(s_asked_for - zero));
            } else {
                win_start(zero, net_ms, slot, n, ids);
            }
        }
    }
    if (FTM_XCH >= 3 && s_win) xch3_tick(net_ms);
    if (s_win && s_sess == SESS_WAIT && net_ms >= s_win + s_call_ms && s_ready) call();
    s_ticked_at = net_ms;
}

#include "mesh.h"
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include "ble.h"
#include "slog.h"
#include "esp_log.h"
#include "esp_rom_crc.h"
#include "esp_attr.h"
#include "esp_rtc_time.h"
#include "esp_timer.h"
#include "host/ble_hs.h"  // error codes from ble_send_frame
#include "ftm.h"
#include "scan.h"
#include "stats.h"
#include "tlog.h"

static const char *TAG = "mesh";

// ---- wire format (design/ble-protocol.md, "Network") ------------------------------
// Frame: u8 version, u8 type, u32 sender's network ms (0 from phones), then by type:
//   HELLO      u16 node/origin id, u8 kind, u8 flags (bit0: admin wants items on this link)
//   ITEMS      items: u16 origin, u8 stream, u32 the low 32 bits of the event's network ms, u8 len, payload.
//              Stream 4: an event. Between buttons (from 2026-12-29), 5 or 6 goes before each origin's first event in
//              a frame, with no payload: its time is of the event of that origin's before it in the sender's log. A
//              receiver without that one takes none of them and asks again (EVSUM). 6: the sender has a gap there
//              itself (older ones have gone from its log), so they're taken anyway
//   HEARTBEAT  u32 hash of the sender's event list (0 to phones); to buttons then the link report (ble.h,
//              BLE_LINK_REPORT_LEN: our PHY and coding, TX power, filtered RSSI of the peer, mobile)
//   EVSUM      u8 flags (bit0 first part, bit1 last part), entries: u16 origin, u32 low bits of the newest
//              event time held (0 none)
//   LOGREQ     (phones) u32 network ms: send the log from each origin's snapshot at or before it (0: from
//              each origin's latest snapshot; 1: everything), whatever this page said it has. The live cursor
//              goes back for it: pages from before 2026-12-17 (Get the last hour, Get everything)
//   BACKFILL   (phones) u32 from, u32 to (network ms, low 32 bits; from 1: from the start; 0: stop): the
//              events in that window, on a cursor of its own that sends when live has nothing, up to 3 in flight. (button to
//              page) u8 255 done and u8 1 if anything older is held (0: nothing), or 254 stopped
// Event payload: u8 type and its data (a snapshot's starts with the high 40 bits of its time). Per origin,
// in time order: each link reads them from the timeline ring with its own cursor (see "events" below).
// A page sends its own events (origin: the page) the same way: each frame starts with the newest of its
// events it has seen come back (an anchor), so a button takes them only in sequence (see take_admin_ev).
//   SCAN       report items (scan.h), each starting with its length: what buttons hear (design/trackers.md)
//   MUTE       entries: u16 origin, u8 seconds (0: unmute): "don't send me this origin's reports for now"
//   NAMEREQ    (phones) send me every device name you know
//   NAMES      u16 origin, name records (scan.h), as many as fit
//   RANGEREQ   (phones) send me every FTM range you know
//   RANGES     entries: u16 from, u16 to, u16 cm (0xFFFF: no answer), u8 spread (5 cm), u16 age s
#define FRAME_VERSION 2
enum { F_HELLO = 1, F_ITEMS = 2, F_HEARTBEAT = 3, F_EVSUM = 5, F_LOGREQ = 6, F_SCAN = BLE_FRAME_TYPE_SCAN, F_MUTE = 8, F_NAMEREQ = 9, F_NAMES = 10, F_RANGEREQ = 11, F_RANGES = 12, F_SLOGREQ = 13, F_SLOG = 14, F_NAMES2 = 15, F_BACKFILL = 16, F_LINKPHY = 17 };
enum { S_EV = 4, S_PREV = 5, S_GAP = 6 };
enum { K_NONE = 0, K_BUTTON = 1, K_ADMIN = 2 };
// A button's hello flags: bit1 it serves a page's backfill; bit2 turn your mesh on (and power on, if off); bit3 and
// tell other nodes for SPREAD_HELLO_MS. (bit0 is a page's: it wants items on this link.)
#define HELLO_BACKFILL 2
#define HELLO_TURN_ON 4
#define HELLO_SPREAD 8
#define HDR 6
#define ITEM_HDR 8

#define MAX_LINKS CONFIG_BT_NIMBLE_MAX_CONNECTIONS

#define HB_MS 1000            // heartbeat on every link
#define FRESH_MS 3000         // a button link counts as working if heard from this recently
#define MISMATCH_MS 30000     // event lists differ this long: list them again (a safety net)
#define DATA_GAP_MIN_MS 30    // at most one data frame per link per connection interval, and this
#define OFF_DROP_MS 3000      // powered off, or the mesh setting off: button links are dropped after this (time to
                              // say so, and to pass on what was just done)
#define TURN_ON_MS 120000     // a Power on or Mesh on action makes nodes reach out for this long, network time
#define SPREAD_HELLO_MS 30000 // a hello saying "turn mesh on, and tell others": this long, local time
#define REACH_N 8             // single nodes being reached at once
#define EV_SCAN 256           // records the cursor reads per data frame at most (skipped ones included)
#define EV_PER_FRAME 24
#define EV_ITEM_MAX (1 + 5 + TLOG_PL_MAX)
#define SUM_AGAIN_MS 1500     // events refused (an earlier one didn't come): our list goes again, at most this often

typedef struct {
    bool used, ready, central, active;
    uint16_t conn;
    uint8_t kind;
    uint16_t peer;
    uint32_t last_rx, last_hb, last_data, mismatch_since;
    uint32_t sum_at;  // local ms our event list last went
    uint16_t miss_id; // events refused: this origin's (0: none), up to this time (network ms, low bits) didn't come
    uint32_t miss_t;
    bool want_sum, hello_sent;
} link_t;

static link_t s_l[MAX_LINKS];
// Events per link (by s_l index): a cursor in the timeline ring, and per origin (by tlog slot) the
// newest event the peer has, and the newest this link's cursor has sent. If the peer's list says it has
// less than that, the cursor goes back.
typedef struct {
    bool ready;  // the peer's event list has come: send
    tlog_cur_t cur;
    uint16_t id[TLOG_ORIGINS];
    int64_t pos[TLOG_ORIGINS], passed[TLOG_ORIGINS];
    uint64_t listed;
} ev_link_t;
static ev_link_t s_ev[MAX_LINKS];

// Scan reports (design/trackers.md, "Spreading"): not events. Kept in RAM only, in a ring of the items
// this button made or took in, and sent from there on each link with its own cursor, skipping the
// link it came from, items from the peer itself, origins the peer has muted, and anything older than
// SR_STALE_MS (a backlog). Each button takes each origin's reports from one link (the first to bring a new
// one) and mutes any other link that brings it the same report, for MUTE_S; if the reports stop coming
// (the link that brought them dropped, or went quiet longer than the origin's own gap), it unmutes them.
#define SR_SLOTS 96
#define SR_STALE_MS 8000
#define SR_FRAMES 6        // scan frames per link per connection interval, at most
#define MUTE_S 30          // a mute lasts this long; a report the same link brings again after it, mutes again
#define MUTE_N 24          // mutes held per link (from the peer); more just mean duplicates
#define MUTE_AGAIN_MS 2000 // the same origin on the same link isn't muted again sooner than this
#define SO_N 32            // origins whose reports are tracked (a few more than ever report)
#define GAP_MIN_MS 3000    // an origin's reports stopped coming: unmute after this, or 3 of its gaps if longer
#define NAMES_FRAMES 2     // name frames to a page per tick
#define SR_OWN 0xFF        // an item's source: this button
_Static_assert(MAX_LINKS <= 16, "links are a 16-bit mask");

typedef struct {
    uint8_t n, src;  // length; the link (s_l index) it came from, or SR_OWN
    uint16_t origin;
    uint32_t at;     // local ms it was put in
    uint8_t b[SCAN_ITEM_MAX];
} sr_t;
static sr_t s_sr[SR_SLOTS];
static uint32_t s_sr_head;  // items ever put in (the slot is this mod SR_SLOTS)

typedef struct {
    uint32_t next, last;  // the next item to look at; when it last sent
    uint16_t mute_o[MUTE_N];
    uint32_t mute_until[MUTE_N];
    bool nm_on;      // a page asked for names: going through them
    int nm_k, nm_idx;
    bool rg_on;      // ... for the ranges
    int rg_pos;
    uint8_t lg;      // ... for the scan log (slog.h): 1 its info, 2 a sector's bytes, 3 "no more"
    int lg_sector, lg_off, lg_end;
    uint32_t lg_seq;
} sl_t;
static sl_t s_sl[MAX_LINKS];

typedef struct {
    bool used;
    uint16_t origin;
    uint8_t seq;      // the newest
    uint32_t seen;    // bit k: seq - k has come
    int8_t up;        // the link its reports come from (-1: none yet)
    uint16_t muted;   // links this button has muted for it
    uint16_t unmute_pend;  // links an unmute for it was refused on: sent again each tick until it goes
    uint32_t last_new, mute_at, gap;  // local ms; its usual gap between periods (smoothed)
} so_t;
static so_t s_so[SO_N];

static int64_t s_jump_us;  // network time jumps not yet taken by mesh_take_jump (64-bit: a fresh button joining jumps far)
static mesh_ev_fn s_on_ev;
static uint16_t s_me;
// Network time: 64-bit ms, forward-only (everyone moves to the furthest-ahead clock it hears). Local ms
// (esp_timer, from the crystal while awake) + s_net_off_us, kept in µs (esp_timer's own unit; on air it's whole
// ms: net_take says why that needs care). It's carried across deep sleep and every reset
// but a power-on by the LP timer: s_nt pairs the offset with the two timers' difference, so a start adds the
// time away. The pair is taken again every loop pass and just before a deep sleep (mesh_time_save), so the LP
// timer (the RC oscillator, up to about a percent off) counts only the time since then. Until 2026-12-25 it was
// taken only at a start, so the LP timer's error over the whole time awake came in at the next one: minutes after
// hours up, and when it was ahead, the whole network jumped to it.
static int64_t s_net_off_us;
static int64_t s_now_us;  // esp_timer at the start of this mesh_tick (s_now's reading, in µs)
static RTC_NOINIT_ATTR struct {
    int64_t off_us;   // s_net_off_us (µs from 2026-12-28, with a new check value: before, ms)
    int64_t rtc0_us;  // LP timer less esp_timer, when saved (the LP timer at esp_timer's 0, by what they read then)
    uint32_t check;
} s_nt;
static uint32_t nt_check(void) { return esp_rom_crc32_le(0x6E75u, (const uint8_t *)&s_nt, offsetof(typeof(s_nt), check)); }
static void nt_save(void)
{
    s_nt.off_us = s_net_off_us;
    s_nt.rtc0_us = esp_rtc_get_time_us() - esp_timer_get_time();
    s_nt.check = nt_check();
}
static uint32_t s_now;
static bool s_off, s_nomesh;
static uint32_t s_off_since;  // since links have been unwanted (off, or the mesh setting off)

void mesh_set_off(bool off)
{
    if (off == s_off) return;
    if (!s_off && !s_nomesh) s_off_since = s_now;
    s_off = off;
    if (off) ftm_setup_done();  // (no window will come to end it)
    ESP_LOGI(TAG, "%s", off ? "powered off: dropping button links shortly" : "on: button links allowed");
}

void mesh_set_mesh(bool on)
{
    if (!on == s_nomesh) return;
    if (!s_off && !s_nomesh) s_off_since = s_now;
    s_nomesh = !on;
    ESP_LOGI(TAG, "mesh %s", on ? "on: button links allowed" : "off: dropping button links shortly");
}

static bool links_dropped(void) { return (s_off || s_nomesh) && s_now - s_off_since >= OFF_DROP_MS; }

// ---- turning nodes on ---------------------------------------------------------------
// A recent Power on all or Mesh on all (or a hello saying "tell others") makes this node spread it: for that while
// it connects to nodes whose adverts say they don't want links first (they're the ones that need it), then the
// others as usual, and its hellos say "turn mesh on, and tell others", whatever the advert said. A recent Power on or
// Mesh on to one node makes it connect to that one, flag or not, and say "turn mesh on" to it alone. A later Power off
// or Mesh off ends either; one to a single node leaves that node out of the spreading.
static void (*s_turn_on_fn)(void);
void mesh_on_turn_on(void (*fn)(void)) { s_turn_on_fn = fn; }
static uint32_t s_spread_until;  // local ms (0: not spreading)
static int64_t s_spread_t;       // the network time of what started it (a hello's: when it was heard)
static int64_t s_on_t;           // the newest Power on all or Mesh on all
static struct {
    uint16_t id;
    uint32_t until;  // local ms (0: free)
    int64_t t;
} s_reach[REACH_N];
static struct {
    uint16_t id;
    int64_t t;  // when it was switched off, by itself (0: free)
} s_leave[REACH_N];  // nodes not to turn on while spreading: switched off since the last on to all, or to them

static void leave_out(uint16_t id, int64_t t, bool out)
{
    int k = -1;  // its slot, else (to leave it out) the oldest
    for (int i = 0; i < REACH_N && k < 0; i++)
        if (s_leave[i].t && s_leave[i].id == id) k = i;
    if (!out) {
        if (k >= 0 && t > s_leave[k].t) s_leave[k].t = 0;
        return;
    }
    if (k < 0) {
        k = 0;
        for (int i = 1; i < REACH_N; i++)
            if (s_leave[i].t < s_leave[k].t) k = i;
    }
    s_leave[k].id = id;
    s_leave[k].t = t;
}
static bool left_out(uint16_t id)
{
    for (int i = 0; i < REACH_N; i++)
        if (s_leave[i].t > s_on_t && s_leave[i].id == id) return true;
    return false;
}

static bool live_until(uint32_t until) { return until && (int32_t)(until - s_now) > 0; }
static bool spreading(void) { return live_until(s_spread_until); }
static bool reaching(uint16_t id)
{
    for (int i = 0; i < REACH_N; i++)
        if (live_until(s_reach[i].until) && (!id || s_reach[i].id == id)) return true;
    return false;
}

static void spread_from(int64_t t, uint32_t until)
{
    if (!spreading()) ESP_LOGI(TAG, "turning nodes on: for %lu s", (unsigned long)((until - s_now) / 1000));
    if (!spreading() || (int32_t)(until - s_spread_until) > 0) s_spread_until = until | 1;
    if (t > s_spread_t) s_spread_t = t;
}

void mesh_turn_on_event(uint16_t target, int64_t t, bool on)
{
    if (target == s_me) return;
    int64_t left = t + TURN_ON_MS - mesh_net_ms64();
    if (on) {
        if (left <= 0) return;  // (history)
        if (left > TURN_ON_MS) left = TURN_ON_MS;
        uint32_t until = s_now + (uint32_t)left;
        if (target == MESH_ALL) {
            if (t > s_on_t) {
                s_on_t = t;
                ble_reach_again();  // (a new one: every node may be tried again, from now)
            }
            spread_from(t, until);
            return;
        }
        leave_out(target, t, false);
        ble_reach_again();
        int k = -1;  // its slot, else a free or ended one, else the first
        for (int i = 0; i < REACH_N && k < 0; i++)
            if (live_until(s_reach[i].until) && s_reach[i].id == target) k = i;
        for (int i = 0; i < REACH_N && k < 0; i++)
            if (!live_until(s_reach[i].until)) k = i;
        if (k < 0) k = 0;
        if (s_reach[k].id != target || t > s_reach[k].t) s_reach[k].t = t;
        s_reach[k].id = target;
        s_reach[k].until = until | 1;
        ESP_LOGI(TAG, "turning %04X on: for %lu s", target, (unsigned long)(left / 1000));
    } else {
        if (target == MESH_ALL && t > s_spread_t) s_spread_until = 0;
        if (target != MESH_ALL) leave_out(target, t, true);
        for (int i = 0; i < REACH_N; i++)
            if ((target == MESH_ALL || s_reach[i].id == target) && t > s_reach[i].t) s_reach[i].until = 0;
    }
}

// For ble.c, at each node advert: 0 don't reach out, 1 this node is being reached, 2 spreading: every node, those that
// don't want links first. id 0: anything at all. Not with this node's own mesh off (or off): its links would go at once.
static int reach_fn(uint16_t id)
{
    if (s_off || s_nomesh) return 0;
    if (reaching(id)) return 1;
    return spreading() && !(id && left_out(id)) ? 2 : 0;
}

static inline uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static inline uint32_t rd32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static inline void wr16(uint8_t *p, uint16_t v) { p[0] = v; p[1] = v >> 8; }
static inline void wr32(uint8_t *p, uint32_t v) { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }

uint32_t mesh_net_ms(void) { return (uint32_t)((s_now_us + s_net_off_us) / 1000); }
int64_t mesh_net_ms64(void) { return (esp_timer_get_time() + s_net_off_us) / 1000; }

// A network time heard from another button, v in whole ms. The sender truncated its clock, so it was somewhere in
// v.000 to v.999: if ours is before v.000 it was ahead, and ours moves to exactly v.000, never further. (Taking v as
// ahead of ours by whole ms, as before 2026-12-28, ratcheted: Alice at 5.999 hearing Bob's 6 went to 6.999, ticked
// to 7 and told Bob, who went on to 7.9..., about 1 ms per exchange with next to no time passing.) Ours can then
// only come closer to the fastest clock (less the link's latency), from below, and never goes back.
static int64_t net_take(int64_t v)
{
    int64_t d = v * 1000 - (esp_timer_get_time() + s_net_off_us);
    if (d <= 0) return 0;
    s_net_off_us += d;
    s_jump_us += d;
    nt_save();
    return d;
}

void mesh_time_init(bool keep)
{
    int64_t rtc0 = esp_rtc_get_time_us() - esp_timer_get_time();
    if (keep && s_nt.check == nt_check() && rtc0 >= s_nt.rtc0_us) s_net_off_us = s_nt.off_us + (rtc0 - s_nt.rtc0_us);
    else s_net_off_us = 0;
    nt_save();
    ESP_LOGI(TAG, "network time %lld ms (%s)", (long long)mesh_net_ms64(), keep ? "carried" : "from 0");
}

void mesh_time_save(void) { nt_save(); }

void mesh_time_floor(int64_t t)
{
    int64_t now = mesh_net_ms64();
    if (t <= now) return;
    net_take(t);
    ESP_LOGI(TAG, "network time moved on %lld ms, to after the newest logged event", (long long)(t - now));
}

int64_t mesh_take_jump(void)
{
    int64_t j = s_jump_us / 1000;  // (whole ms; the rest waits for the next)
    s_jump_us -= j * 1000;
    return j;
}

// ---- links ------------------------------------------------------------------------

static link_t *link_get(uint16_t conn, bool create, bool central)
{
    link_t *free_l = NULL;
    for (int i = 0; i < MAX_LINKS; i++) {
        if (s_l[i].used && s_l[i].conn == conn) return &s_l[i];
        if (!s_l[i].used && !free_l) free_l = &s_l[i];
    }
    if (!create || !free_l) return NULL;
    memset(free_l, 0, sizeof *free_l);
    free_l->used = true;
    free_l->conn = conn;
    free_l->central = central;
    free_l->last_rx = s_now;
    memset(&s_ev[free_l - s_l], 0, sizeof s_ev[0]);
    memset(&s_sl[free_l - s_l], 0, sizeof s_sl[0]);
    s_sl[free_l - s_l].next = s_sr_head;  // reports from now on (a backlog is stale)
    return free_l;
}

static bool link_fresh(const link_t *l)
{
    return l->used && l->ready && l->kind == K_BUTTON && s_now - l->last_rx < FRESH_MS;
}

// What this button holds, as a hash of "origin up to time" (order doesn't matter).
static uint32_t digest(void)
{
    uint32_t d = 0;
    for (int s = 0; s < TLOG_ORIGINS; s++) {
        uint16_t id;
        int64_t newest;
        if (!tlog_origin(s, &id, &newest) || !newest) continue;
        uint8_t b[6];
        wr16(b, id);
        wr32(b + 2, (uint32_t)newest);
        d ^= esp_rom_crc32_le(0, b, sizeof b);
    }
    return d;
}

// ---- frames -----------------------------------------------------------------------

typedef struct {
    uint8_t b[BLE_FRAME_MAX];
    size_t n, max;
} fb_t;

static void fb_start(fb_t *f, uint8_t type, size_t max)
{
    f->max = max > sizeof f->b ? sizeof f->b : max;
    f->b[0] = FRAME_VERSION;
    f->b[1] = type;
    wr32(f->b + 2, mesh_net_ms());
    f->n = HDR;
}

static bool fb_item(fb_t *f, uint16_t origin, uint8_t stream, uint32_t ver, const uint8_t *p, uint8_t len)
{
    if (f->n + ITEM_HDR + len > f->max) return false;
    uint8_t *q = f->b + f->n;
    wr16(q, origin);
    q[2] = stream;
    wr32(q + 3, ver);
    q[7] = len;
    memcpy(q + ITEM_HDR, p, len);
    f->n += ITEM_HDR + len;
    return true;
}

// control: a small one-off frame (hello, heartbeat, event summary, mute): it may use room the stream can't
// (ble_send_frame). Everything sent is resent from what's held here if refused, never queued as bytes.
static bool fb_send_as(link_t *l, const fb_t *f, bool control)
{
    // Nothing goes on a link before our hello: the peer takes no items (and no time) from a link until it has had
    // it, so anything sent first would be dropped there, and an event counted as sent here would be lost. Refused
    // like a busy link: the callers send it again later.
    if (!l->hello_sent && f->b[1] != F_HELLO) return false;
    int rc = ble_send_frame(l->conn, f->b, f->n, control);
    if (rc == 0) {
        stats_frame(l->kind == K_BUTTON ? STATS_KIND_BUTTON : STATS_KIND_PHONE, f->b[1], false, f->n);
        return true;
    }
    if (rc != BLE_HS_ENOMEM && rc != BLE_HS_EBUSY && rc != BLE_HS_ENOTCONN)  // (not yet discovered: tried again)
        ESP_LOGW(TAG, "conn %d: send frame type %d: %d", l->conn, f->b[1], rc);
    return false;
}
static bool fb_send(link_t *l, const fb_t *f) { return fb_send_as(l, f, false); }
static bool fb_send_ctl(link_t *l, const fb_t *f) { return fb_send_as(l, f, true); }

static void send_hello(link_t *l)
{
    fb_t f;
    fb_start(&f, F_HELLO, 32);
    wr16(f.b + HDR, s_me);
    f.b[HDR + 2] = K_BUTTON;
    uint8_t fl = HELLO_BACKFILL;  // (from 2026-12-17)
    uint16_t to = ble_link_node_id(l->conn);
    if (spreading() && !left_out(to)) fl |= HELLO_TURN_ON | HELLO_SPREAD;
    else if (reaching(to)) fl |= HELLO_TURN_ON;
    f.b[HDR + 3] = fl;
    // The network time's high 32 bits, of the same reading as the header's low 32 (fb_start: s_now, not esp_timer,
    // so a rollover between two readings can't put it 2^32 out). From 2026-12-19: buttons agree on all 64 bits.
    wr32(f.b + HDR + 4, (uint32_t)(((s_now_us + s_net_off_us) / 1000) >> 32));
    f.n = HDR + 8;
    if (fb_send_ctl(l, &f)) l->hello_sent = true;  // (else the tick sends it again: a page needs it to know us)
}

static void send_heartbeat(link_t *l)
{
    fb_t f;
    fb_start(&f, F_HEARTBEAT, 32);
    wr32(f.b + HDR, l->kind == K_BUTTON ? digest() : 0);
    f.n = HDR + 4;
    if (l->kind == K_BUTTON && ble_link_report(l->conn, f.b + f.n)) f.n += BLE_LINK_REPORT_LEN;
    if (fb_send_ctl(l, &f)) l->last_hb = s_now;
}

// ---- events -----------------------------------------------------------------------
// Each link has a cursor in the timeline ring and sends what it reads, each origin's records in that
// origin's time order (the ring has them so). Live events are the cursor reaching the tail; a catch-up
// is the cursor starting further back. Per origin the cursor sends only what the peer hasn't got, and
// only in sequence for it: from a record at or before the peer's newest, or from a snapshot. Every event
// crosses every link, once.

static ev_link_t *ev_of(const link_t *l) { return &s_ev[l - s_l]; }
static int64_t widen(int64_t near, uint32_t low32) { return near + (int32_t)(low32 - (uint32_t)near); }

// The peer's newest for an origin's slot (the slot's record is reset if another origin took it).
static int64_t ev_pos(ev_link_t *E, int s, uint16_t id)
{
    if (E->id[s] != id) {
        E->id[s] = id;
        E->pos[s] = E->passed[s] = 0;
    }
    return E->pos[s];
}

// Where the cursor starts: the sector that has the first event the peer is missing (tlog_seek), so every origin's
// records can be placed in time from there. first: a new link (else it goes back only for an origin the cursor has
// already sent past that the peer turns out not to have). req: a page asked for the log from `from` (0: from the
// latest snapshots), whatever it has.
static void ev_plan(link_t *l, bool first, bool req, int64_t from)
{
    ev_link_t *E = ev_of(l);
    bool phone = l->kind == K_ADMIN, back = first || req;
    static int64_t want[TLOG_ORIGINS];  // give it this origin's after this (-1: nothing to give)
    for (int s = 0; s < TLOG_ORIGINS; s++) {
        want[s] = -1;
        uint16_t id;
        int64_t newest, snap_t;
        if (!tlog_origin(s, &id, &newest)) continue;
        int64_t pos = ev_pos(E, s, id);
        if (req) pos = E->pos[s] = E->passed[s] = 0;
        bool held = tlog_latest_snap(s, &snap_t) != 0;
        // A page's new link: live from the newer of where its copy ends and the origin's latest snapshot, so the
        // state now comes first; anything between its copy and that snapshot is the backfill's (from 2026-12-20:
        // it went from where the copy ended, oldest first, so the page caught up through the hours missed).
        if (phone && first && !req && held && pos < snap_t) {
            pos = E->pos[s] = snap_t - 1;
            E->passed[s] = 0;
        }
        if (newest <= pos || !held || (l->kind == K_BUTTON && id == l->peer)) continue;
        if (!req && !first && pos < E->passed[s]) back = true;
        want[s] = req && !from ? snap_t - 1 : pos;
    }
    if (!back) return;
    int64_t us = esp_timer_get_time();
    uint32_t tail = tlog_tail(), start = req && from ? tlog_from(from < 0 ? 0 : from) : tlog_seek(want);
    us = esp_timer_get_time() - us;
    tlog_cur_init(&E->cur, start);
    for (int s = 0; s < TLOG_ORIGINS; s++) E->passed[s] = 0;
    ESP_LOGI(TAG, "conn %d: events from %lu (tail %lu, found in %lu us)%s", l->conn, (unsigned long)start,
             (unsigned long)tail, (unsigned long)us, req ? ", asked for" : "");
}

// Test load (serial "c"): every button link gets the whole log again, from its start, as a page's request would,
// the heavy catch-up of a button that's been away for hours. (Its peers already have it all and ignore it.)
void mesh_replay_all(void)
{
    for (int i = 0; i < MAX_LINKS; i++)
        if (s_l[i].used && s_l[i].kind == K_BUTTON) ev_plan(&s_l[i], false, true, -1);
}

// "Origin A up to time T", for everything this button holds: once when a link to a button comes up, and
// again if the heartbeats keep disagreeing.
static bool send_evsum(link_t *l)
{
    size_t max = ble_frame_max(l->conn);
    fb_t f;
    bool first = true;
    int s = 0;
    for (;;) {
        fb_start(&f, F_EVSUM, max);
        f.b[HDR] = first ? 1 : 0;
        f.n = HDR + 1;
        for (; s < TLOG_ORIGINS && f.n + 6 <= f.max; s++) {
            uint16_t id;
            int64_t newest;
            if (!tlog_origin(s, &id, &newest) || !newest) continue;
            wr16(f.b + f.n, id);
            wr32(f.b + f.n + 2, (uint32_t)newest);
            f.n += 6;
        }
        bool last = s >= TLOG_ORIGINS;
        if (last) f.b[HDR] |= 2;
        if (!fb_send_ctl(l, &f)) return false;
        first = false;
        if (last) break;
    }
    l->want_sum = false;
    l->sum_at = s_now;
    return true;
}

// Test load (serial "b"): tell every linked button we have nothing (an empty summary), so each sends us its
// whole catch-up at once, as to a button back after hours away. (We have it all already and drop it.)
void mesh_pretend_behind(void)
{
    for (int i = 0; i < MAX_LINKS; i++) {
        link_t *l = &s_l[i];
        if (!l->used || l->kind != K_BUTTON) continue;
        fb_t f;
        fb_start(&f, F_EVSUM, 32);
        f.b[HDR] = 1 | 2;  // first and last part, no origins listed
        f.n = HDR + 1;
        fb_send_ctl(l, &f);
    }
}

static void on_evsum(link_t *l, const uint8_t *p, size_t n)
{
    if (n < 1) return;
    ev_link_t *E = ev_of(l);
    uint8_t flags = p[0];
    p++, n--;
    if (flags & 1) E->listed = 0;
    for (; n >= 6; p += 6, n -= 6) {
        uint16_t id = rd16(p);
        uint32_t low = rd32(p + 2);
        int s = tlog_slot(id);
        if (s < 0) continue;  // one we've nothing of: it sends it to us, by its own plan
        ev_pos(E, s, id);
        int64_t newest = tlog_newest(id);
        E->pos[s] = low && newest ? widen(newest, low) : 0;
        E->listed |= 1ULL << s;
    }
    if (!(flags & 2)) return;
    // Last part: whatever they didn't list, they don't have.
    for (int s = 0; s < TLOG_ORIGINS; s++) {
        uint16_t id;
        int64_t newest;
        if ((E->listed & (1ULL << s)) || !tlog_origin(s, &id, &newest)) continue;
        ev_pos(E, s, id);
        E->pos[s] = 0;
    }
    ev_plan(l, !E->ready, false, 0);
    E->ready = true;
}

static void on_logreq(link_t *l, const uint8_t *p, size_t n)
{
    if (l->kind != K_ADMIN) return;
    uint32_t from = n >= 4 ? rd32(p) : 0;  // (1: everything)
    ev_plan(l, true, true, from == 1 ? -1 : from ? widen(mesh_net_ms64(), from) : 0);
    ev_of(l)->ready = true;
}

// ---- a page's backfill ---------------------------------------------------------------
// Older events for a page, one time window at a time as the page asks (newest first: it asks for the last hour,
// then the hours before that, back to what it already has), on a cursor of its own: a frame of it goes only when
// the live cursor has nothing to send, and while fewer than 3 frames are in flight on the link (the link's stream
// cap is 4: one is always left for live and the rest). Each item carries its own time (a snapshot's whole, the rest as the
// low 32 bits, which the page places within 24 days of the last one it has from that origin), so the two cursors'
// items can arrive mixed. It reads from a snapshot at or before the window's start for every origin (tlog_from)
// up to where the log ended when asked, and sends what's in the window. Held only while it runs.
enum { BF_DONE = 255, BF_STOPPED = 254 };
typedef struct {
    tlog_cur_t cur;
    uint32_t stop;
    int64_t from, to;  // the window (from 0: from the start)
    bool older;        // something older than the window is held (the page asks for the next one back)
    uint8_t end;       // over: the note still to send (0: it's running)
} bf_t;
static bf_t *s_bf[MAX_LINKS];

// Its end, to the page: u8 255 done (u8 1: more held before the window; 0: nothing older) or 254 stopped.
static bool bf_note(link_t *l, const bf_t *B)
{
    fb_t f;
    fb_start(&f, F_BACKFILL, 16);
    f.b[HDR] = B->end;
    f.b[HDR + 1] = B->older;
    f.n = HDR + 2;
    return fb_send_ctl(l, &f);
}

static void bf_free(const link_t *l)
{
    int i = (int)(l - s_l);
    free(s_bf[i]);
    s_bf[i] = NULL;
}

// Over: its note, sent now or by the tick.
static void bf_end(link_t *l, uint8_t why)
{
    bf_t *B = s_bf[l - s_l];
    ESP_LOGI(TAG, "conn %d: backfill %s%s", l->conn, why == BF_DONE ? "done" : "stopped",
             why == BF_DONE && B->older ? ", more before it" : "");
    B->end = why;
    if (bf_note(l, B)) bf_free(l);
}

// u32 from, u32 to: network ms, low 32 bits (from 1: from the start of the log); from 0: stop.
static void on_backfill(link_t *l, const uint8_t *p, size_t n)
{
    if (l->kind != K_ADMIN || n < 8) return;
    uint32_t from = rd32(p), to = rd32(p + 4);
    int i = (int)(l - s_l);
    if (!from) {
        if (s_bf[i] && !s_bf[i]->end) bf_end(l, BF_STOPPED);
        return;
    }
    if (!s_bf[i] && !(s_bf[i] = malloc(sizeof(bf_t)))) {
        ESP_LOGW(TAG, "conn %d: no memory for a backfill", l->conn);
        return;
    }
    bf_t *B = s_bf[i];
    memset(B, 0, sizeof *B);
    int64_t now = mesh_net_ms64();
    B->from = from == 1 ? 0 : widen(now, from);
    B->to = widen(now, to);
    uint32_t begin = tlog_from(B->from);
    B->stop = tlog_tail();
    // Older ones held: before where it reads from (unless that's the start of the log), or met on the way.
    B->older = B->from && begin > tlog_oldest();
    tlog_cur_init(&B->cur, begin);
    ESP_LOGI(TAG, "conn %d: backfill %lld s to %lld s ago, from %lu to %lu", l->conn, (long long)(now - B->from) / 1000,
             (long long)(now - B->to) / 1000, (unsigned long)begin, (unsigned long)B->stop);
    if (begin >= B->stop) bf_end(l, BF_DONE);
}

// A frame of it into f: what's in the window, as the cursor places it.
static int bf_fill(bf_t *B, fb_t *f)
{
    int n = 0;
    for (int k = 0; k < EV_SCAN && n < EV_PER_FRAME && B->cur.addr < B->stop; k++) {
        uint32_t at = B->cur.addr;
        tlog_rec_t r;
        if (!tlog_read(&B->cur, &r)) break;
        if (!r.t) continue;  // (one the cursor can't place yet: before its origin's first snapshot from here)
        if (r.t < B->from) {
            B->older = true;
            continue;
        }
        if (r.t >= B->to) continue;
        uint8_t b[EV_ITEM_MAX];
        int bn = 0;
        b[bn++] = r.type;
        if (r.type == TLOG_SNAP)
            for (int k2 = 0; k2 < 5; k2++) b[bn++] = (uint8_t)((r.t >> 24) >> (8 * k2));
        memcpy(b + bn, r.pl, r.n);
        bn += r.n;
        if (!fb_item(f, r.origin, S_EV, (uint32_t)r.t, b, (uint8_t)bn)) {
            B->cur.addr = at;  // (read again next time: the same, as for the live cursor)
            break;
        }
        n++;
    }
    return n;
}

// Its frame, when the live cursor had nothing for this link, while fewer than BF_INFLIGHT_MAX frames are in flight on
// it (of any kind: the link's stream cap is 4, so live and the rest always have one; a frame or two of scan reports
// or a heartbeat no longer hold it back, as "nothing in flight" did: about a third of its speed, 2026-12-17).
#define BF_INFLIGHT_MAX 3
static void bf_send(link_t *l)
{
    bf_t *B = s_bf[l - s_l];
    if (!B || B->end || ble_link_inflight(l->conn) >= BF_INFLIGHT_MAX) return;
    fb_t f;
    fb_start(&f, F_ITEMS, ble_frame_max(l->conn));
    static tlog_cur_t undo;  // (static: big; the game loop is the only caller)
    undo = B->cur;
    if (!bf_fill(B, &f)) {
        if (B->cur.addr >= B->stop) bf_end(l, BF_DONE);
        return;
    }
    if (!fb_send(l, &f)) B->cur = undo;
    else l->last_data = s_now;
}

static void bf_tick(link_t *l)  // (its note, if it couldn't go when it ended)
{
    bf_t *B = s_bf[l - s_l];
    if (B && B->end && bf_note(l, B)) bf_free(l);
}

// The time an event item stands for (0: can't be placed); moves p past the type (and a snapshot's time).
static int64_t ev_time(uint16_t id, uint32_t ver, const uint8_t **p, uint8_t *len, uint8_t *type)
{
    if (*len < 1 || !id) return 0;
    *type = (*p)[0];
    (*p)++, (*len)--;
    if (*type == TLOG_SNAP) {
        if (*len < 5) return 0;
        int64_t hi = 0;
        for (int k = 4; k >= 0; k--) hi = hi << 8 | (*p)[k];
        *p += 5, *len -= 5;
        return hi << 24 | (ver & 0xFFFFFF);
    }
    int64_t newest = tlog_newest(id);
    return newest ? widen(newest, ver) : 0;  // (a sender starts every origin at a snapshot)
}

static void ev_taken(link_t *src, uint16_t id, int64_t t)
{
    ev_link_t *E = ev_of(src);
    int s = tlog_slot(id);
    if (s < 0) return;
    ev_pos(E, s, id);
    if (t > E->pos[s]) E->pos[s] = t;
}

// An event from another button.
static void take_ev(link_t *src, uint16_t id, uint32_t ver, const uint8_t *p, uint8_t len)
{
    uint8_t type;
    int64_t t = ev_time(id, ver, &p, &len, &type);
    if (!t) return;
    bool added = id != s_me && tlog_add(id, t, type, p, len);
    ev_taken(src, id, t);
    if (added && s_on_ev) s_on_ev(id, t, type, p, len);
}

// A page's own event (its admin actions). Taken only in sequence: the page starts each frame with the
// newest of its events it has seen come back from the network (the anchor), so the run is joined on to
// what this button has, or starts at a snapshot. A run that doesn't join on (this button hasn't got as far
// as the anchor yet, or a frame was lost) is left: the page sends it again, and the button it went to
// before passes the missing ones on meanwhile.
static void take_admin_ev(link_t *src, uint16_t id, uint32_t ver, const uint8_t *p, uint8_t len, bool *joined)
{
    uint8_t type;
    int64_t t = ev_time(id, ver, &p, &len, &type);
    if (!t) {
        *joined = false;
        return;
    }
    if (t <= tlog_newest(id)) {
        *joined = true;  // have it
        return;
    }
    if (!*joined && type != TLOG_SNAP) return;
    *joined = tlog_add(id, t, type, p, len);
    if (!*joined) return;
    // (not marked as had on the page's link: it gets it back from the log, and that's how it knows it's in)
    if (s_on_ev) s_on_ev(id, t, type, p, len);
}

// Events for one link into the frame. On a failed send the caller puts the cursor back (*undo). The first of each
// origin's in the frame has the time of the one before it in front (S_PREV), so a peer that hasn't got that one (a
// frame was lost, or the link broke with some on their way) refuses them instead of leaving a hole it can't see.
typedef struct {
    int8_t s;
    int64_t t;
} ev_sent_t;
static int ev_fill(link_t *l, fb_t *f, ev_sent_t *sent)
{
    ev_link_t *E = ev_of(l);
    int n = 0;
    for (int k = 0; k < EV_SCAN && n < EV_PER_FRAME; k++) {
        uint32_t at = E->cur.addr;
        tlog_rec_t r;
        if (!tlog_read(&E->cur, &r)) break;
        int s = tlog_slot(r.origin);
        if (!r.t || s < 0) continue;
        int64_t upto = ev_pos(E, s, r.origin);  // it has this origin's up to here, with this frame's
        if (r.t <= upto) continue;
        bool begun = false;
        for (int j = n - 1; j >= 0 && !begun; j--)
            if (sent[j].s == s) begun = true, upto = sent[j].t;
        // In sequence: the one before it is one it has. If not (older ones have gone from the log), from a snapshot,
        // which can be placed whatever it has.
        bool gap = !r.prev || r.prev > upto;
        if (gap && r.type != TLOG_SNAP) continue;
        uint8_t b[EV_ITEM_MAX];
        int bn = 0;
        b[bn++] = r.type;
        if (r.type == TLOG_SNAP)
            for (int k2 = 0; k2 < 5; k2++) b[bn++] = (uint8_t)((r.t >> 24) >> (8 * k2));
        memcpy(b + bn, r.pl, r.n);
        bn += r.n;
        size_t before = f->n;
        // (Too long to go with it in the smallest frames: on its own, unchecked. None is today.)
        if (l->kind == K_BUTTON && !begun && HDR + 2 * ITEM_HDR + (size_t)bn <= f->max)
            fb_item(f, r.origin, gap ? S_GAP : S_PREV, (uint32_t)r.prev, NULL, 0);
        if (!fb_item(f, r.origin, S_EV, (uint32_t)r.t, b, (uint8_t)bn)) {
            f->n = before;
            E->cur.addr = at;  // (read again next time, the same: its origin's place in time put back too)
            E->cur.ctx[s] = r.prev;
            break;
        }
        sent[n].s = (int8_t)s;
        sent[n].t = r.t;
        n++;
    }
    return n;
}

// Events for one link, as many as fit in one frame; the cursor moves on only if it went.
static void send_data(link_t *l)
{
    if (l->kind == K_ADMIN && !l->active) return;
    if (l->kind != K_BUTTON && l->kind != K_ADMIN) return;
    ev_link_t *E = ev_of(l);
    if (!E->ready) return;
    fb_t f;
    fb_start(&f, F_ITEMS, ble_frame_max(l->conn));
    static tlog_cur_t undo;  // (static: big; the game loop is the only caller)
    ev_sent_t ev[EV_PER_FRAME];
    undo = E->cur;
    int n_ev = ev_fill(l, &f, ev);
    if (!n_ev) {  // (nothing to send, or the cursor went over records the peer has)
        if (E->cur.addr >= tlog_tail()) bf_send(l);
        return;
    }
    if (!fb_send(l, &f)) {
        E->cur = undo;
        return;
    }
    for (int k = 0; k < n_ev; k++) {
        int s = ev[k].s;
        if (ev[k].t > E->pos[s]) E->pos[s] = ev[k].t;
        if (ev[k].t > E->passed[s]) E->passed[s] = ev[k].t;
    }
    l->last_data = s_now;
}

static bool link_has_data(const link_t *l)
{
    if (l->kind == K_ADMIN && !l->active) return false;
    if (l->kind != K_BUTTON && l->kind != K_ADMIN) return false;
    const ev_link_t *E = &s_ev[l - s_l];
    const bf_t *B = s_bf[l - s_l];
    return E->ready && (E->cur.addr < tlog_tail() || (B && !B->end));
}

// ---- scan reports ---------------------------------------------------------------------

static void sr_put(uint8_t src, const uint8_t *item, uint8_t n)
{
    sr_t *s = &s_sr[s_sr_head % SR_SLOTS];
    s->n = n;
    s->src = src;
    s->origin = rd16(item + 1);
    s->at = s_now;
    memcpy(s->b, item, n);
    s_sr_head++;
}

static void own_report(const uint8_t *item, uint8_t n) { sr_put(SR_OWN, item, n); }

static so_t *so_get(uint16_t origin)
{
    so_t *free_o = NULL, *old = NULL;
    for (int k = 0; k < SO_N; k++) {
        so_t *o = &s_so[k];
        if (o->used && o->origin == origin) return o;
        if (!o->used) {
            if (!free_o) free_o = o;
        } else if (!old || (int32_t)(o->last_new - old->last_new) < 0) {
            old = o;
        }
    }
    so_t *o = free_o ? free_o : old;  // (an origin pushed out leaves any mutes it had to run out by themselves)
    memset(o, 0, sizeof *o);
    o->origin = origin;
    o->up = -1;
    return o;
}

// A report's sequence number: SEQ_NEWEST, SEQ_LATE (not had, but older than the newest: it came a slower
// way, or out of order), or SEQ_COPY.
enum { SEQ_COPY, SEQ_NEWEST, SEQ_LATE };
static int so_new(so_t *o, uint8_t seq)
{
    if (!o->used) {
        o->used = true;
        o->seq = seq;
        o->seen = 1;
        return SEQ_NEWEST;
    }
    int d = (int8_t)(seq - o->seq);
    if (d > 0) {
        o->seen = (d >= 32 ? 0 : o->seen << d) | 1;
        o->seq = seq;
        return SEQ_NEWEST;
    }
    if (d > -32) {
        uint32_t bit = 1u << -d;
        if (o->seen & bit) return SEQ_COPY;
        o->seen |= bit;
        return SEQ_LATE;
    }
    o->seq = seq;  // far behind: it restarted (its numbers start anywhere)
    o->seen = 1;
    return SEQ_NEWEST;
}

static bool send_mute(link_t *l, uint16_t origin, uint8_t secs)
{
    fb_t f;
    fb_start(&f, F_MUTE, 32);
    wr16(f.b + HDR, origin);
    f.b[HDR + 2] = secs;
    f.n = HDR + 3;
    return fb_send_ctl(l, &f);  // (a mute lost: the copies keep coming, and it's tried again; an unmute: unmute_pend)
}

// Lets every link muted for this origin send it again (its reports stopped coming the way they came).
static void so_unmute(so_t *o, const char *why)
{
    if (!o->muted) return;
    for (int k = 0; k < MAX_LINKS; k++)
        if ((o->muted & (1u << k)) && s_l[k].used && s_l[k].ready && s_l[k].kind == K_BUTTON && !send_mute(&s_l[k], o->origin, 0))
            o->unmute_pend |= (uint16_t)(1u << k);
    ESP_LOGI(TAG, "reports from %04X: %s, unmuting the other links", o->origin, why);
    o->muted = 0;
    o->up = -1;
}

static void on_scan(link_t *l, const uint8_t *p, size_t n)
{
    if (l->kind != K_BUTTON) return;
    int li = (int)(l - s_l);
    uint16_t bit = (uint16_t)(1u << li);
    while (n >= 1) {
        size_t in = 1u + p[0];
        if (in > n) break;
        if (in >= SCAN_ITEM_HDR && in <= SCAN_ITEM_MAX) {
            uint16_t origin = rd16(p + 1);
            if (origin != s_me && origin) {
                so_t *o = so_get(origin);
                int got = so_new(o, p[3]);
                if (got != SEQ_COPY) {
                    if (o->up != li && (got == SEQ_NEWEST || o->up < 0)) {
                        o->up = (int8_t)li;  // the first to bring a new one is the way it comes now
                        o->muted &= ~bit;
                    }
                    uint32_t dt = s_now - o->last_new;
                    if (o->last_new && dt > 50 && dt < 60000) o->gap = o->gap ? (o->gap * 3 + dt) / 4 : dt;  // (items of one period come together)
                    o->last_new = s_now;
                    sr_put((uint8_t)li, p, (uint8_t)in);
                    scan_take(p, (uint8_t)in);
                    ftm_take(p, (uint8_t)in);
                } else if (o->up < 0) {
                    o->up = (int8_t)li;
                } else if (o->up != li && (!(o->muted & bit) || s_now - o->mute_at >= MUTE_AGAIN_MS)) {
                    o->unmute_pend &= (uint16_t)~bit;  // (muted again: an unmute still waiting is out of date)
                    send_mute(l, origin, MUTE_S);
                    o->muted |= bit;
                    o->mute_at = s_now;
                }
            }
        }
        p += in;
        n -= in;
    }
}

static void on_mute(link_t *l, const uint8_t *p, size_t n)
{
    if (l->kind != K_BUTTON) return;
    sl_t *S = &s_sl[l - s_l];
    for (; n >= 3; p += 3, n -= 3) {
        uint16_t origin = rd16(p);
        int at = -1, soonest = 0;
        for (int k = 0; k < MUTE_N; k++) {
            if (S->mute_o[k] == origin && origin) at = k;
            if ((int32_t)(S->mute_until[k] - S->mute_until[soonest]) < 0) soonest = k;
        }
        if (!p[2]) {
            if (at >= 0) S->mute_o[at] = 0, S->mute_until[at] = 0;
            continue;
        }
        if (at < 0) at = soonest;  // (a free entry has run out long ago)
        S->mute_o[at] = origin;
        S->mute_until[at] = (s_now + p[2] * 1000u) | 1;
    }
}

static bool muted(const sl_t *S, uint16_t origin)
{
    for (int k = 0; k < MUTE_N; k++)
        if (S->mute_o[k] == origin && S->mute_until[k] && (int32_t)(S->mute_until[k] - s_now) > 0) return true;
    return false;
}

// Reports for one link, a few frames' worth: everything since its cursor that it should have.
static void send_scan(link_t *l)
{
    int li = (int)(l - s_l);
    sl_t *S = &s_sl[li];
    bool phone = l->kind == K_ADMIN;
    if ((phone && !l->active) || (!phone && l->kind != K_BUTTON)) {
        S->next = s_sr_head;  // (a passive page link gets none; made active, it starts from now)
        return;
    }
    if (s_sr_head - S->next > SR_SLOTS) S->next = s_sr_head - SR_SLOTS;  // fallen behind the ring: lost
    if (S->next == s_sr_head) return;
    size_t max = ble_frame_max(l->conn);
    for (int k = 0; k < SR_FRAMES && S->next != s_sr_head; k++) {
        fb_t f;
        fb_start(&f, F_SCAN, max);
        uint32_t at = S->next;
        for (; at != s_sr_head; at++) {
            const sr_t *s = &s_sr[at % SR_SLOTS];
            if (s->src == li || s_now - s->at > SR_STALE_MS) continue;
            if (!phone && (s->origin == l->peer || muted(S, s->origin))) continue;
            if (f.n + s->n > f.max) break;
            memcpy(f.b + f.n, s->b, s->n);
            f.n += s->n;
        }
        if (f.n == HDR) {
            S->next = at;
            break;
        }
        if (!fb_send(l, &f)) break;  // (tried again next time from the same place)
        S->next = at;
        S->last = s_now;
    }
}

// The names a page asked for: this button's own, then those it has from the others' reports.
static void send_names(link_t *l)
{
    sl_t *S = &s_sl[l - s_l];
    if (!S->nm_on) return;
    size_t max = ble_frame_max(l->conn);
    for (int frames = 0; frames < NAMES_FRAMES;) {
        fb_t f;
        fb_start(&f, F_NAMES2, max);  // (9-byte records, with the interval: F_NAMES had 8)
        uint16_t origin = 0;
        int idx = S->nm_idx;
        int got = scan_names(S->nm_k, s_me, &origin, &idx, f.b + HDR + 2, (int)((f.max - HDR - 2) / SCAN_NAME2_LEN));
        if (got < 0) {
            S->nm_on = false;
            return;
        }
        if (got) {
            wr16(f.b + HDR, origin);
            f.n = HDR + 2 + (size_t)got * SCAN_NAME2_LEN;
            if (!fb_send(l, &f)) return;
            frames++;
        }
        S->nm_idx = idx;
        if (idx >= 256) S->nm_k++, S->nm_idx = 0;
    }
}

// The ranges a page asked for (after the names).
static void send_ranges(link_t *l)
{
    sl_t *S = &s_sl[l - s_l];
    if (!S->rg_on || S->nm_on) return;
    size_t max = ble_frame_max(l->conn);
    for (int frames = 0; frames < NAMES_FRAMES; frames++) {
        fb_t f;
        fb_start(&f, F_RANGES, max);
        int pos = S->rg_pos;
        int got = ftm_ranges(&pos, f.b + HDR, (int)((f.max - HDR) / 9));
        if (!got) {
            S->rg_on = false;
            return;
        }
        f.n = HDR + (size_t)got * 9;
        if (!fb_send(l, &f)) return;
        S->rg_pos = pos;
    }
}

// The scan log, to a page that asks (F_SLOGREQ: u8 0 the info; u8 1, u32 seq: the first sector after seq).
// F_SLOG: u8 0, the info (slog_info); u8 1, u32 seq, u16 offset, bytes; u8 2, u32 seq, u16 length: that sector's
// end; u8 3: no sector after it.
static void send_slog(link_t *l)
{
    sl_t *S = &s_sl[l - s_l];
    if (!S->lg) return;
    size_t max = ble_frame_max(l->conn);
    for (int frames = 0; frames < 4; frames++) {
        fb_t f;
        fb_start(&f, F_SLOG, max);
        uint8_t *q = f.b + HDR;
        if (S->lg == 1) {
            q[0] = 0;
            f.n = HDR + 1 + (size_t)slog_info(q + 1);
        } else if (S->lg == 3) {
            q[0] = 3;
            f.n = HDR + 1;
        } else if (S->lg_off >= S->lg_end) {
            q[0] = 2;
            wr32(q + 1, S->lg_seq);
            wr16(q + 5, (uint16_t)S->lg_end);
            f.n = HDR + 7;
        } else {
            q[0] = 1;
            wr32(q + 1, S->lg_seq);
            wr16(q + 5, (uint16_t)S->lg_off);
            int room = (int)(f.max - HDR - 7), want = S->lg_end - S->lg_off;
            int got = slog_read(S->lg_sector, S->lg_off, q + 7, want < room ? want : room);
            if (!got) { S->lg_off = S->lg_end; continue; }
            f.n = HDR + 7 + (size_t)got;
            if (!fb_send(l, &f)) return;
            S->lg_off += got;
            continue;
        }
        if (!fb_send(l, &f)) return;
        S->lg = 0;
        return;
    }
}

static void on_slogreq(link_t *l, const uint8_t *p, size_t n)
{
    sl_t *S = &s_sl[l - s_l];
    if (n >= 1 && p[0] == 0) {
        S->lg = 1;
    } else if (n >= 5 && p[0] == 1) {
        uint32_t seq;
        int k = slog_next(rd32(p + 1), &seq);
        if (k < 0) {
            S->lg = 3;
            return;
        }
        S->lg = 2;
        S->lg_sector = k;
        S->lg_seq = seq;
        S->lg_off = 0;
        S->lg_end = slog_used(k);
    }
}

static void scan_link_down(int li)
{
    uint16_t bit = (uint16_t)(1u << li);
    for (int k = 0; k < SO_N; k++) {
        so_t *o = &s_so[k];
        if (!o->used) continue;
        o->muted &= ~bit;
        if (o->up == li) so_unmute(o, "the link they came on dropped");
        if (o->up == li) o->up = -1;
    }
}

// Ranging needs the network's time (the rounds are at network times everyone works out alike), which comes over
// button links: none, no ranging. After starting (or coming back on) it waits for the network to form, which is
// also when nodes are still being put in place: until 3 links and the search for more is over, or 60 s.
#define FTM_WAIT_MS 60000
#define FTM_WAIT_LINKS 3
#define FTM_ALONE_FAILS 6
static bool ftm_ready(void)
{
    static bool go, was_off = true;
    static uint32_t from;
    if (s_off) { was_off = true; go = false; return false; }
    if (was_off) { was_off = false; from = s_now; }
    int n = 0;
    for (int i = 0; i < MAX_LINKS; i++) n += link_fresh(&s_l[i]);
    // The mesh setting off: ranging that had started goes on without links, on the schedule it has (the others drop
    // this node from theirs in time, and it drops them: alone, it has no rounds), until a run of sessions fails: the
    // others are probably on a new schedule, or network time has drifted too far.
    if (!n && s_nomesh && go) {
        if (ftm_fail_run() < FTM_ALONE_FAILS) return true;
        ESP_LOGI(TAG, "ranging stopped: mesh off, and %d sessions failed in a row", ftm_fail_run());
        go = false;
    }
    if (!n) return false;
    if (!go && ((n >= FTM_WAIT_LINKS && !ble_finding()) || s_now - from >= FTM_WAIT_MS)) {
        go = true;
        ESP_LOGI(TAG, "ranging from now: %d links, %lu s after starting", n, (unsigned long)((s_now - from) / 1000));
    }
    return go;
}

// Wi-Fi isn't touched at all (not even the driver's init, which ties it into light sleep) until the mesh has 3
// links and 1 s more, or a link and 30 s after boot (without one there's nothing to range with), and never while ranging is switched off in the settings: the IDF's Wi-Fi
// set up but stopped, with auto light sleep, is where both core dumps of 2026-12-10 crashed (vTaskStepTick's assert
// after a light sleep ran long). (Once set up it stays so, stopped, if ranging is switched off later.)
#define WIFI_LINKS 3
#define WIFI_AFTER_LINKS_MS 1000
#define WIFI_AFTER_BOOT_MS 30000
static void wifi_gate(void)
{
    static bool done;
    static uint32_t links_at;  // local ms the mesh first had WIFI_LINKS (0: not yet)
    if (done || !ftm_enabled()) return;
    int n = 0;
    for (int i = 0; i < MAX_LINKS; i++) n += link_fresh(&s_l[i]);
    if (n >= WIFI_LINKS && !links_at) links_at = s_now | 1;
    uint32_t boot_ms = (uint32_t)(esp_timer_get_time() / 1000);
    bool links = links_at && s_now - links_at >= WIFI_AFTER_LINKS_MS;
    if (!links && (!n || boot_ms < WIFI_AFTER_BOOT_MS)) return;
    done = true;
    ESP_LOGI(TAG, "Wi-Fi from now: %d links, %lu s after boot", n, (unsigned long)(boot_ms / 1000));
    ftm_init();
}

static void scan_tick_links(void)
{
    {
        int nl = 0;
        for (int i = 0; i < MAX_LINKS; i++) nl += link_fresh(&s_l[i]);
        ble_mesh_solo(nl == 0);
    }
    scan_tick(s_now, mesh_net_ms64(), s_me, !s_off, ble_listening(), own_report);
    wifi_gate();
    ftm_tick(s_now, mesh_net_ms64(), s_me, ftm_ready(), own_report);
    for (int k = 0; k < SO_N; k++) {
        so_t *o = &s_so[k];
        for (int j = 0; o->used && o->unmute_pend && j < MAX_LINKS; j++) {
            uint16_t b = (uint16_t)(1u << j);
            if (!(o->unmute_pend & b)) continue;
            link_t *u = &s_l[j];
            if (!u->used || !u->ready || u->kind != K_BUTTON || send_mute(u, o->origin, 0)) o->unmute_pend &= (uint16_t)~b;
        }
        if (!o->used || !o->muted) continue;
        uint32_t gap = o->gap * 3 > GAP_MIN_MS ? o->gap * 3 : GAP_MIN_MS;
        if (s_now - o->last_new > gap) so_unmute(o, "stopped coming");
    }
}

// ---- taking frames in --------------------------------------------------------------

static void on_items(link_t *l, const uint8_t *p, size_t n)
{
    bool joined = false;
    uint16_t refused[EV_PER_FRAME];  // origins whose events in this frame don't join on to what we have
    int nr = 0;
    while (n >= ITEM_HDR) {
        uint16_t id = rd16(p);
        uint8_t s = p[2];
        uint32_t ver = rd32(p + 3);
        uint8_t len = p[7];
        if (ITEM_HDR + len > n) break;
        if ((s == S_PREV || s == S_GAP) && l->kind == K_BUTTON) {
            int64_t newest = tlog_newest(id);
            bool miss = s == S_PREV && id != s_me && (!newest || (int32_t)(ver - (uint32_t)newest) > 0);
            if (miss) {
                refused[nr < EV_PER_FRAME ? nr++ : 0] = id;
                l->miss_id = id;  // (asked for by the tick: miss_ask)
                l->miss_t = ver;
            }
        } else if (s == S_EV && l->kind == K_BUTTON) {
            bool no = false;
            for (int k = 0; k < nr; k++) no |= refused[k] == id;
            if (!no) take_ev(l, id, ver, p + ITEM_HDR, len);
        }
        else if (s == S_EV && l->kind == K_ADMIN && id == l->peer) take_admin_ev(l, id, ver, p + ITEM_HDR, len, &joined);
        p += ITEM_HDR + len;
        n -= ITEM_HDR + len;
    }
}

// Events were refused: our list goes to that peer again, unless they've come since (it may be sending them already, or
// another link did).
static void miss_ask(link_t *l)
{
    if (!l->miss_id || s_now - l->sum_at < SUM_AGAIN_MS) return;
    int64_t newest = tlog_newest(l->miss_id);
    if (!newest || (int32_t)(l->miss_t - (uint32_t)newest) > 0) {
        ESP_LOGI(TAG, "conn %d: some of %04X's events didn't come: asking again", l->conn, l->miss_id);
        l->want_sum = true;
    }
    l->miss_id = 0;
}

static void on_hello(link_t *l, const uint8_t *p, size_t n, uint32_t net_lo)  // (net_lo: the frame header's time)
{
    if (n < 4) return;
    uint16_t id = rd16(p);
    uint8_t kind = p[2];
    bool active = p[3] & 1;
    if (kind == K_BUTTON) {
        if (id == s_me) return;
        // Its whole network time (a hello from 2026-12-19 on: the high 32 bits after the flags; older ones have only
        // the header's low 32, which on_frame compares): forward to it if it's ahead, as on_frame does with the low
        // bits, which alone can't tell clocks 2^32 ms apart. Taken even from a link about to be dropped (off).
        if (n >= 8) {
            int64_t d = net_take((int64_t)((uint64_t)rd32(p + 4) << 32 | net_lo));
            if (d >= 1000) ESP_LOGI(TAG, "network clock +%lld ms (from %04X's hello)", (long long)(d / 1000), id);
        }
        bool turn_on = p[3] & HELLO_TURN_ON;
        if (turn_on) {
            bool was_off = s_off || s_nomesh;
            ESP_LOGI(TAG, "conn %d: button %04X says turn the mesh on%s", l->conn, id, p[3] & HELLO_SPREAD ? ", and tell others" : "");
            if (s_turn_on_fn) s_turn_on_fn();  // (power on and the mesh setting on, now: so the link stays)
            // (Only a node this turned on tells others from the hello: one that was on hears of a recent action from
            // its links' events anyway, and hellos between nodes that are on would keep the spreading going.)
            if ((p[3] & HELLO_SPREAD) && was_off) {
                spread_from(mesh_net_ms64(), s_now + SPREAD_HELLO_MS);
                ble_reach_again();  // (its first connect at once)
            }
        }
        if (links_dropped()) {
            ESP_LOGI(TAG, "conn %d: button %04X while %s, dropping", l->conn, id, s_off ? "off" : "the mesh is off");
            ble_drop(l->conn);
            return;
        }
        // A button we already have a working link to (both connected at once): ble.c drops one.
        bool fresh_l = !l->ready || l->peer != id;
        ble_set_link_kind(l->conn, LINK_BUTTON);
        l->kind = K_BUTTON;
        l->peer = id;
        l->ready = true;
        if (fresh_l) {
            ESP_LOGI(TAG, "conn %d: button %04X (%s)", l->conn, id, l->central ? "we connected" : "it connected");
            l->want_sum = true;
        }
    } else if (kind == K_ADMIN) {
        bool was = l->ready && l->active;
        ble_set_link_kind(l->conn, LINK_PHONE);
        l->kind = K_ADMIN;
        l->peer = id;
        l->ready = true;
        l->active = active;
        if (active != was) ESP_LOGI(TAG, "conn %d: phone %04X, %s", l->conn, id, active ? "active" : "passive");
        if (!active) {
            s_ev[l - s_l].ready = false;  // until it's active again and says what it has
            bf_free(l);                   // (its backfill too: the page asks again)
        }
    } else {
        return;
    }
    if (kind == K_ADMIN) l->hello_sent = false;  // (a page's hello always gets ours back: it may be a new page)
    if (!l->hello_sent) send_hello(l);
}

static void on_frame(link_t *l, const uint8_t *p, size_t n)
{
    if (n < HDR || p[0] != FRAME_VERSION) return;
    stats_frame(l->kind == K_BUTTON ? STATS_KIND_BUTTON : STATS_KIND_PHONE, p[1], true, n);
    l->last_rx = s_now;
    uint32_t their_net = rd32(p + 2);
    if (l->kind == K_BUTTON && their_net) {
        // (Only forward: everyone ends up on the furthest-ahead clock. The low 32 bits, placed nearest ours.)
        int64_t mine = mesh_net_ms64();
        int64_t d = net_take(mine + (int32_t)(their_net - (uint32_t)mine));
        if (d > 1000000) ESP_LOGI(TAG, "network clock +%lld ms (from %04X)", (long long)(d / 1000), l->peer);
    }
    switch (p[1]) {
    case F_HELLO:
        on_hello(l, p + HDR, n - HDR, their_net);
        break;
    case F_ITEMS:
        if (l->ready) on_items(l, p + HDR, n - HDR);
        break;
    case F_HEARTBEAT:
        // A slow check: lists that still disagree after MISMATCH_MS (not just events on their way) are listed again.
        if (l->kind == K_BUTTON && n >= HDR + 4 + BLE_LINK_REPORT_LEN) ble_link_peer(l->conn, p + HDR + 4);
        if (l->ready && l->kind == K_BUTTON && n >= HDR + 4) {
            if (rd32(p + HDR) == digest()) l->mismatch_since = 0;
            else if (!l->mismatch_since) l->mismatch_since = s_now | 1;
            else if (s_now - l->mismatch_since > MISMATCH_MS) {
                l->want_sum = true;
                l->mismatch_since = s_now | 1;
            }
        }
        break;
    case F_EVSUM:
        if (l->ready && (l->kind == K_BUTTON || l->active)) on_evsum(l, p + HDR, n - HDR);
        break;
    case F_LOGREQ:
        if (l->ready && l->active) on_logreq(l, p + HDR, n - HDR);
        break;
    case F_LINKPHY:  // (a page: u8 1 this link fast, 0 back to Coded)
        if (l->kind != K_BUTTON && n >= HDR + 1) ble_phone_fast(l->conn, p[HDR] == 1);
        break;
    case F_BACKFILL:
        if (l->ready && l->active) on_backfill(l, p + HDR, n - HDR);
        break;
    case F_SCAN:
        if (l->ready) on_scan(l, p + HDR, n - HDR);
        break;
    case F_MUTE:
        if (l->ready) on_mute(l, p + HDR, n - HDR);
        break;
    case F_NAMEREQ:
        if (l->ready && l->kind == K_ADMIN) {
            sl_t *S = &s_sl[l - s_l];
            S->nm_on = true;
            S->nm_k = S->nm_idx = 0;
        }
        break;
    case F_SLOGREQ:
        if (l->ready && l->kind == K_ADMIN) on_slogreq(l, p + HDR, n - HDR);
        break;
    case F_RANGEREQ:
        if (l->ready && l->kind == K_ADMIN) {
            s_sl[l - s_l].rg_on = true;
            s_sl[l - s_l].rg_pos = 0;
        }
        break;
    default:
        break;
    }
}

// ---- neighbours --------------------------------------------------------------------

static int fresh_neighbours(uint16_t *ids, link_t **links)
{
    int n = 0;
    for (int k = 0; k < MAX_LINKS && n < MESH_MAX_NEIGHBOURS; k++) {
        if (!link_fresh(&s_l[k])) continue;
        bool dup = false;
        for (int j = 0; j < n; j++) dup |= ids[j] == s_l[k].peer;
        if (dup) continue;
        if (links) links[n] = &s_l[k];
        ids[n++] = s_l[k].peer;
    }
    // Sorted, so the list compares equal whatever order the links are in.
    for (int a = 1; a < n; a++)
        for (int b = a; b > 0 && ids[b - 1] > ids[b]; b--) {
            uint16_t t = ids[b];
            ids[b] = ids[b - 1];
            ids[b - 1] = t;
            if (links) {
                link_t *tl = links[b];
                links[b] = links[b - 1];
                links[b - 1] = tl;
            }
        }
    return n;
}

int mesh_neighbours(uint16_t *ids, int8_t *rssi, uint8_t *phy)
{
    link_t *links[MESH_MAX_NEIGHBOURS];
    int n = fresh_neighbours(ids, links);
    for (int k = 0; k < n; k++) {
        rssi[k] = 127;
        phy[k] = 0;
        ble_link_quality(links[k]->conn, &rssi[k], &phy[k]);
    }
    return n;
}

uint16_t mesh_id(void) { return s_me; }

int mesh_button_links(void)
{
    uint16_t ids[MESH_MAX_NEIGHBOURS];
    return fresh_neighbours(ids, NULL);
}

// ---- init and tick ----------------------------------------------------------------

void mesh_init(mesh_ev_fn on_ev)
{
    s_on_ev = on_ev;
    ble_set_reach_fn(reach_fn);
}

void mesh_flush(void)
{
    for (int k = 0; k < MAX_LINKS; k++)
        if (s_l[k].used && s_l[k].ready && link_has_data(&s_l[k])) send_data(&s_l[k]);
}

int32_t mesh_send_in(uint32_t now)
{
    int32_t best = -1;
    for (int k = 0; k < MAX_LINKS; k++) {
        const link_t *l = &s_l[k];
        if (!l->used || !l->ready || !link_has_data(l)) continue;
        int32_t gap = (int32_t)ble_conn_itvl_ms(l->conn);
        if (gap < DATA_GAP_MIN_MS) gap = DATA_GAP_MIN_MS;
        int32_t in = gap - (int32_t)(now - l->last_data);
        if (in <= 0) in = gap;
        if (best < 0 || in < best) best = in;
    }
    return best;
}

void mesh_tick(uint32_t now)
{
    s_now = now;
    s_now_us = esp_timer_get_time();
    if (!s_me) {
        s_me = ble_node_id();
        if (!s_me) return;
        ESP_LOGI(TAG, "node %04X", s_me);
    }

    ble_ev_t e;
    for (int k = 0; k < 32 && ble_poll_event(&e); k++) {
        link_t *l = link_get(e.conn, e.kind != BLE_EV_DOWN, e.central);
        if (!l) continue;
        if (e.kind == BLE_EV_UP) {
            send_hello(l);
        } else if (e.kind == BLE_EV_DOWN) {
            if (l->kind) ESP_LOGI(TAG, "conn %d: %s %04X gone", l->conn, l->kind == K_BUTTON ? "button" : "phone", l->peer);
            scan_link_down((int)(l - s_l));
            bf_free(l);
            l->used = false;
        } else {
            on_frame(l, e.data, e.len);
        }
    }

    // Powered off (or the mesh setting off) for a moment: let go of the other buttons (phones stay).
    if (links_dropped()) {
        for (int k = 0; k < MAX_LINKS; k++) {
            link_t *l = &s_l[k];
            if (!l->used || l->kind != K_BUTTON || l->ready == false) continue;
            ESP_LOGI(TAG, "conn %d: %s, dropping button %04X", l->conn, s_off ? "off" : "mesh off", l->peer);
            ble_drop(l->conn);
            l->ready = false;  // until the disconnect arrives
        }
    }

    scan_tick_links();
    for (int k = 0; k < MAX_LINKS; k++) {
        link_t *l = &s_l[k];
        if (l->used && !l->hello_sent) send_hello(l);  // (refused, or not yet discovered: until it goes)
        if (!l->used || !l->ready) continue;
        if (l->kind == K_BUTTON) miss_ask(l);
        if (l->want_sum && l->kind == K_BUTTON) send_evsum(l);
        uint32_t gap = ble_conn_itvl_ms(l->conn);
        if (gap < DATA_GAP_MIN_MS) gap = DATA_GAP_MIN_MS;
        if (now - l->last_data >= gap && link_has_data(l)) send_data(l);
        if (now - s_sl[k].last >= gap) send_scan(l);  // (events first: they're what the game runs on)
        if (l->kind == K_ADMIN) send_names(l), send_ranges(l), send_slog(l), bf_tick(l);
        if (now - l->last_hb >= HB_MS) send_heartbeat(l);
    }
}

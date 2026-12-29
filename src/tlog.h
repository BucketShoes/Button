// The timeline log: every button's events, kept in a ring of 4 KB flash sectors in the "timeline"
// partition (see design/lines-timeline.md, "Timeline"). For the game loop only (not thread-safe).
//
// Record (after the ring's own length byte): u16 origin, u24 the low bits of its network ms, u8 type,
// then the payload. A snapshot (TLOG_SNAP) has the high 40 bits of the time first, so it places
// itself; every other record is read as the first time at or after the record before it from the
// same origin. An origin's records are always in its own time order, unique to the ms, and less than
// an hour apart unless the later one is a snapshot (the origin writes one first), so this is never
// ambiguous. Records of an origin before its first snapshot in the ring can't be placed: skipped.
#pragma once
#include <stdbool.h>
#include <stdint.h>

#define TLOG_SNAP 0        // record type 0 is a snapshot; the rest are up to the caller (main.c)
#define TLOG_PL_MAX 100    // payload bytes after the type (a snapshot: after its time); a Coded frame fits one
#define TLOG_ORIGINS 48    // origins kept track of (the oldest is forgotten beyond this)
#define TLOG_SNAP_GAP_MS (60 * 60 * 1000)  // an origin writes a snapshot first after this long quiet

typedef struct {
    uint16_t origin;
    int64_t t;      // network ms (0: couldn't be placed)
    int64_t prev;   // the time of the record before it from the same origin (0: not known; it may be gone since)
    uint8_t type;
    uint8_t n;      // payload bytes
    uint8_t pl[TLOG_PL_MAX];
} tlog_rec_t;

// A reader's position in the ring, and what it needs to place times from there.
typedef struct {
    uint32_t addr;  // sector sequence * 4096 + offset: only ever grows
    uint16_t id[TLOG_ORIGINS];
    int64_t ctx[TLOG_ORIGINS];  // the last time read per origin (0: none yet)
} tlog_cur_t;

// Finds the partition, the newest sector and where writing carries on, and the newest record of
// every origin. Returns the newest time in the log (0: none, or no partition).
int64_t tlog_init(void);
// Erases the whole log. Nothing is logged after it until a restart, which starts it again, empty.
void tlog_wipe(void);
// Appends a record. Refused (false) if it's not newer than this origin's newest, or if it isn't a
// snapshot and nothing of this origin can place it.
bool tlog_add(uint16_t origin, int64_t t, uint8_t type, const uint8_t *pl, uint8_t n);
int64_t tlog_newest(uint16_t origin);  // 0: none
// Origins, by slot (0..TLOG_ORIGINS-1): false for an empty slot.
bool tlog_origin(int slot, uint16_t *id, int64_t *newest);
int tlog_slot(uint16_t origin);  // -1: not known
uint32_t tlog_tail(void);    // where the next record will go
uint32_t tlog_oldest(void);  // the first record still in the ring
// Where to read from to give each origin's records after a time (pos, network ms by slot; -1: that origin doesn't
// matter): the start of the newest sector everything asked for is in or after, by a binary search over the sectors'
// indexes, or the oldest record held when it goes back further than that (or than the first sector with an index).
uint32_t tlog_seek(const int64_t *pos);
// Origin `slot`'s latest snapshot still in the ring: its address (0: none) and time (*t).
uint32_t tlog_latest_snap(int slot, int64_t *t);
// The same for every origin's records after time t (t <= 0: everything held). The tail if there's nothing after t.
uint32_t tlog_from(int64_t t);
void tlog_cur_init(tlog_cur_t *c, uint32_t addr);
// The next record at the cursor (false at the tail). r->t is 0 for one it can't place.
bool tlog_read(tlog_cur_t *c, tlog_rec_t *r);

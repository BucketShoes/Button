// Timeline log storage: a ring of 4 KB flash sectors in the "timeline" partition (see
// design/lines-timeline.md, "Timeline"). Records are opaque here: a length byte, then the record.
// Each sector's header carries the full 64-bit network time when it was opened, as the context the
// records' short time fields are read against. For the game loop only (not thread-safe).
#pragma once
#include <stdbool.h>
#include <stdint.h>

#define TLOG_REC_MAX 32  // longest record (bytes, after its length byte)

// Finds the partition and the newest sector, and where writing carries on. false: no timeline
// partition (an old partition table) or flash errors; appends are then dropped.
bool tlog_init(void);
// Appends one record (1..TLOG_REC_MAX bytes). Opening a new sector erases it first, which blocks
// for tens of ms, once every few hundred records. false if not written.
bool tlog_append(const uint8_t *rec, uint8_t len);

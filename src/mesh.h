// Button network over BLE links (see design/ble-network.md, design/ble-protocol.md and design/event-sync.md).
// Everything moves as events: every button logs its own in the timeline ring (tlog.c), and every event
// crosses every link once, each origin's in its own order. A link starts with each side listing what it
// has ("origin A up to time T"); from then on each side sends the other whatever it has that's newer. A
// once-a-second heartbeat carries network time and a hash of that list, a slow check that the two agree.
// Pages (admins) get everything on their active link and send their own events (admin actions), which
// enter the network at that button and are passed on like any other.
// All of it runs on the game loop (mesh_tick); ble.c only carries frames.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define MESH_ALL 0xFFFF  // an admin action's target: every button

// An event from another origin, just added to the log (it arrived over a link). For the game loop: called
// from inside mesh_tick. t: network ms.
typedef void (*mesh_ev_fn)(uint16_t origin, int64_t t, uint8_t type, const uint8_t *pl, uint8_t n);

void mesh_init(mesh_ev_fn on_ev);
void mesh_tick(uint32_t now);
// Sends what's waiting on every link now (before something that stops the radio).
void mesh_flush(void);
// While a link has events (live or a page's history) still to send: ms until a pass would next send one (its
// connection interval after the last, or a whole interval if that's gone: it's waiting for room in flight).
// -1: none waiting. For the game loop's wait when it would otherwise sleep long (auto-off).
int32_t mesh_send_in(uint32_t now);
// Powered off: after a moment (so the others hear it's off) drop links to other buttons and
// refuse new ones; phones stay connected.
void mesh_set_off(bool off);
// The mesh setting (config_t.no_mesh, overruled by a line): off, links to other nodes are dropped after the same
// moment and none are made (unless told to turn the mesh on), as when off; the node itself runs as normal.
void mesh_set_mesh(bool on);
// Turning nodes on (design/ble-network.md, "Turning nodes on"). An admin action seen in the timeline: Power on or
// Mesh on (on), or Power off or Mesh off, to one node or MESH_ALL, at network ms t. Recent ones (TURN_ON_MS) make
// this node reach out to nodes that don't want links, with the "turn mesh on" hello flag.
void mesh_turn_on_event(uint16_t target, int64_t t, bool on);
// Called (from mesh_tick) when a hello says "turn mesh on": power on and the mesh setting on, before it returns.
void mesh_on_turn_on(void (*fn)(void));
// Network time (design/ble-network.md, "Network time"): a forward-only approximation of time, running with the
// fastest clock in the network (any node pushes it forward, nothing pulls it back), so it drifts forward. The low 64
// bits of an unbounded ms count, high bits guessed from context: compare by difference, never by size (a value
// "behind" another is a wrap ahead, not the clock going back). No long-range alignment (it jumps): a planning and
// keeping-in-step metric over the short term only.
uint32_t mesh_net_ms(void);  // the low 32 bits, as on air (as of the last mesh_tick)
int64_t mesh_net_ms64(void);  // the low 64 bits, now
// At every start, before anything else uses network time. keep: carry it on (not after a power-on).
void mesh_time_init(bool keep);
// Keeps network time as it is now for the next start, against the LP timer (RTC RAM, no flash): every loop pass, and
// just before a deep sleep.
void mesh_time_save(void);
// Moves network time forward to t if it's behind (after a power-on: to just after the newest logged
// event, so this button's events stay in order; the time it was unpowered is lost until it hears a
// button further ahead).
void mesh_time_floor(int64_t t);
// How far network time has jumped forward (syncing to other buttons) since the last call, in ms.
int64_t mesh_take_jump(void);
int mesh_button_links(void);
// The working links to other buttons, sorted by node id: each one's id, RSSI (127 unknown) and PHY.
#define MESH_MAX_NEIGHBOURS 10
int mesh_neighbours(uint16_t *ids, int8_t *rssi, uint8_t *phy);
uint16_t mesh_id(void);  // this button's node id (0 before the radio has started)
void mesh_replay_all(void);
void mesh_pretend_behind(void);

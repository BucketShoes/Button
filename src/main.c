// Capture button: team flag / one or two game clocks, controlled by hand or
// over BLE from the web page (docs/index.html).
//
// Modes (settings, stored in NVS, set from the page):
//   teams only   - the ring shows who owns it; no clocks, dashes on the owner's display.
//   one timer    - one shared clock that runs while either team owns it; whoever
//                  owns it when it runs out wins. Shown only on the owner's display.
//   two timers   - reverse chess clock: the owner's clock runs.
//   distance     - teams only, with this node's FTM distances to the nodes beside it on the displays
//                  ("distance mode", by render_displays).
// Clocks count down (win at 0:00) or up (win at the duration, 0 = no limit).
// "Own" is the team in control; "hold" is someone pressing the lid.
//
// Hand controls (face press = OR of the three face switches; the lid counts
// as pressed until DEBOUNCE_MS after the last contact). H = hold time
// setting, default 3 s:
//   hold H        capture: running -> other team; paused -> same team again;
//                 uncaptured -> the team shown from the first moment of the
//                 hold; each press that doesn't capture flips it for the next
//                 press (first one: the first-capture setting, random by default)
//   hold H+4 s    pause (undoes the capture)
//   hold H+9 s    reset
//   hold H+14 s   power off ("HoLd" "oFF" and a falling tone from H+10 s)
//   after a win, a hold of H silences the alarm
//   (all of these but the capture itself count from the end of the capture's
//   call: s_hold_shift)
//   game paused   from the page: no capture; a hold of H+4 s takes this one out
//                 of it, into a regular pause, so the page is never needed
//   3 taps        battery
//   4 taps        its line's letter, colours and place
//   several held together to the reset: they form a line; one alone leaves its
//   BOOT 3 s      power off ("HoLd" "oFF", falling tone; no need to let go)
//   auto-off      any press: straight back on, and it's a game press as usual
//   when off      a hold of 3 s, dark until then; "LEt gO": let go; "tAP" 3, 2, 1: on
//   shipping      the same after a hold of 7 s, with less time for it
//   BOOT 8 s      restore default settings
//
// BLE is on, also while off (slow adverts). Wi-Fi only for ranging (ftm.c).
// Light sleep when idle.

#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/rtc_io.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_pm.h"
#include "esp_random.h"
#include "esp_rom_crc.h"
#include "esp_rom_sys.h"
#include "esp_rtc_time.h"
#include "driver/usb_serial_jtag.h"
#include "hal/usb_serial_jtag_ll.h"
#include "esp_private/periph_ctrl.h"
#include "esp_private/rtc_clk.h"
#include "diag.h"
#include "esp_sleep.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "hal/gpio_ll.h"
#include "hal/wdt_hal.h"
#include "soc/rtc.h"
#include "soc/gpio_struct.h"
#include "soc/io_mux_reg.h"

#include "audio.h"
#include "ble.h"
#include "board.h"
#include "driver/temperature_sensor.h"
#include "mesh.h"
#include "ftm.h"
#include "slog.h"
#include "scan.h"
#include "stats.h"
#include "tlog.h"
#include "update.h"
#include "config.h"
#include "display.h"
#include "leds.h"
#include "sense.h"
#include "esp_private/panic_internal.h"

static const char *TAG = "button";

// ---------------------------------------------------------------- tuning
#define PAUSE_EXTRA_MS   4000  // pause at hold + this
#define RESET_EXTRA_MS   9000  // reset at hold + this
#define OFF_EXTRA_MS     14000 // power off at hold + this (lid held on past the reset)
#define OFF_WARN_DELAY   2000  // "HoLd" "oFF" and the falling tone start this long after the reset
#define DEBOUNCE_MS      50    // the lid is assumed still pressed this long after any contact
#define TAP_MAX_MS       500   // a press shorter than this is a tap
#define TAP_GAP_MS       500   // max hand-off time between taps; also the wait after the last one
#define WIN_ALARM_MS     20000 // win sound repeats this long (or until a hold)
#define WIN_REPEAT_MS    2500
#define PAUSED_LEVEL     14    // ring blink while paused with an owner: only visible close up
#define UNCAPTURED_LEVEL 50    // ring pulse peak while uncaptured, relative to the brightness setting
#define BATT_SHOW_MS     6000
#define BATT_TAP_SHOW_MS 2000  // the same from a triple tap
#define IDENT_MS         3000
#define BOOT_OFF_MS      3000  // BOOT held this long powers off
#define BOOT_FACTORY_MS  8000  // ... and this long restores default settings
#define STATE_PUBLISH_MS 200
#define LOOP_MS          5
#define LOOP_STEP_MS     20     // on, with something moving on the LEDs or a sound due on the second
#define BLINK_HALF_MS    125    // half the displays' fastest blink (the running colon, 4 Hz)

#define CENTRE_LEVEL     64    // team-colour centre LEDs, "medium"
#define RING_LEVEL       255   // ring while owned
#define EXT_LEVEL        128   // external strip, relative to the ring
#define DISP_FULL        8
#define DISP_DIM         4     // un-highlighted display: half of the highlighted one
#define DISP_IDLE        6

#define PROTO_VERSION    4

static const rgb_t WHITE = {255, 255, 255};
// Uncaptured: a pale mint green, unlike any team colour and unlike the white used for counts.
static const rgb_t UNCAPTURED_COLOUR = {70, 255, 128}; //blue over 128 so its cyan at 2% brightness with rounding
static const rgb_t RED = {255, 0, 0};

// Ring positions in clockwise order from north (chain indices).
static const int RING_CW[6] = {3 /*N*/, 2 /*NE*/, 7 /*SE*/, 6 /*S*/, 5 /*SW*/, 4 /*NW*/};

static config_t s_cfg;

// ---------------------------------------------------------------- sounds
// The admin sounds: the same in every sound set (plain synth beeps, so they read as not part of the
// game). The players' sounds are in sounds.c. Square waves carry best on the FS-1540 (resonance
// ~850 Hz); sines sound weak.
static const note_t SND_CLICK[] = {{1, 1, 6, W_NOISE, 255}};
static const note_t SND_SW[3][1] = {
    {{700, 700, 35, W_SQUARE, 180}},
    {{1050, 1050, 35, W_TRI, 255}},
    {{1500, 1500, 35, W_SQUARE, 180}},
};
static note_t s_off_warn[1];  // falling tone from the reset to the lid power-off
// Pause-ward: bright "ding" with a short tail.
static const note_t SND_DING[] = {{1760, 1760, 30, W_SQUARE, 255}, {1760, 1760, 90, W_SQUARE, 110}};
// Reset-ward: low, dissonant "dun-dunn".
static const note_t SND_DOOM[] = {
    {233, 220, 80, W_SQUARE, 255}, {0, 0, 30, W_SQUARE, 0}, {165, 150, 240, W_SQUARE, 255},
};
static const note_t SND_PAUSE[] = {{1200, 300, 450, W_SQUARE, 220}};
static const note_t SND_RESET[] = {  // ominous: slow falling minor steps into a long low growl
    {330, 311, 250, W_SQUARE, 255}, {0, 0, 40, W_SQUARE, 0}, {247, 233, 250, W_SQUARE, 255},
    {0, 0, 40, W_SQUARE, 0}, {175, 110, 1200, W_SQUARE, 255},
};
static const note_t SND_SILENCE[] = {{1200, 1200, 40, W_SQUARE, 200}, {600, 600, 80, W_SQUARE, 200}};
static const note_t SND_BOOT[] = {  // diagnostic: sine 440 / 880 / 1760, then noise, then sweep
    {440, 440, 200, W_SINE, 255}, {880, 880, 200, W_SINE, 255}, {1760, 1760, 200, W_SINE, 255},
    {1, 1, 150, W_NOISE, 160}, {200, 4000, 600, W_TRI, 200},
};
static const note_t SND_STARTUP[] = {{600, 1800, 150, W_TRI, 200}, {1800, 1800, 60, W_TRI, 200}};
static const note_t SND_START[] = {{880, 880, 80, W_SQUARE, 220}, {0, 0, 40, W_SQUARE, 0}, {1760, 1760, 200, W_SQUARE, 255}};
static const note_t SND_BATT[] = {{1000, 1000, 60, W_SINE, 200}, {1500, 1500, 60, W_SINE, 200}};
static const note_t SND_FACTORY[] = {
    {2000, 500, 300, W_SQUARE, 220}, {0, 0, 60, W_SQUARE, 0}, {2000, 500, 300, W_SQUARE, 220},
};
static const note_t SND_OFF_WARN[] = {{1200, 300, 3000, W_SQUARE, 150}};  // BOOT held: falling to power-off
static const note_t SND_OFF[] = {{1200, 200, 500, W_SQUARE, 220}};
static const note_t SND_DENIED[] = {{180, 160, 90, W_SQUARE, 200}, {0, 0, 40, W_SQUARE, 0}, {160, 140, 90, W_SQUARE, 200}};  // a line's rule says no
static const note_t SND_HORN[] = {{220, 220, 900, W_SQUARE, 255}, {0, 0, 120, W_SQUARE, 0}, {220, 220, 900, W_SQUARE, 255}};
#define WHISTLE_NOTES 32
static note_t s_whistle[WHISTLE_NOTES];  // pea-whistle trill, built in sounds_init
#define IDENT_NOTES 80  // up to 10 s of beeps
static note_t s_ident[IDENT_NOTES];

static int s_blip_last_sec[2];  // (the countdown sounds are in sounds.c)

static void admin_sounds_init(void)
{
    for (int i = 0; i < WHISTLE_NOTES; i++) {
        uint16_t f = (i & 1) ? 2100 : 1850;
        s_whistle[i] = (note_t){f, f, 28, W_SQUARE, 255};
    }
    for (int i = 0; i < IDENT_NOTES; i++) {
        s_ident[i] = (i & 1) ? (note_t){0, 0, 150, W_SQUARE, 0} : (note_t){1400, 1400, 100, W_SQUARE, 255};
    }
}

// ---------------------------------------------------------------- the sound set
// The player-facing sounds come from sounds.c, per the set chosen in the settings.
static bool medieval(void) { return s_cfg.sound_set == SOUNDS_MEDIEVAL; }
// The admin sounds are square and triangle waves at full scale, made to match the sci-fi set. The
// medieval instruments come out 5 to 7 dB quieter (RMS over a call or the fanfare), so there the plain
// waves are turned down 6 dB, and the beeps no longer stand over the game's sounds.
#define PLAIN_GAIN_MEDIEVAL 128
static void play(sound_t s)
{
    for (int i = 0; i < s.count; i++) audio_play_from(s.v[i].slot, s.v[i].notes, s.v[i].n, s.v[i].from);
}
static void start_build(uint32_t ms) { play(sounds_build(s_cfg.sound_set, ms)); }  // ends at the capture
static void stop_build(void)
{
    audio_stop(SLOT_BUILD);
    audio_stop(SLOT_BUILD2);
}
static void stop_event(void)
{
    audio_stop(SLOT_EVENT);
    audio_stop(SLOT_EVENT2);
}
static void play_team(int team) { play(sounds_team(s_cfg.sound_set, team)); }
static void play_win(void) { play(sounds_win(s_cfg.sound_set)); }
static void play_blip(int i) { play(sounds_blip(s_cfg.sound_set, i)); }
static void play_let_go(void) { play(sounds_let_go(s_cfg.sound_set)); }

// Sounds the page can play (ids are part of the BLE protocol). The game sounds follow the sound set.
static const note_t SND_TEST_DRUM[] = {{196, 196, 400, W_DRUM, 255}, {0, 0, 200, W_SQUARE, 0}, {147, 147, 400, W_DRUM, 255}};
static const note_t SND_TEST_SNARE[] = {{300, 300, 1200, W_SNARE, 255}};
static const note_t SND_TEST_TIMPANI[] = {{196, 196, 900, W_TIMPANI, 255}};
static const note_t SND_TEST_BELL[] = {{1047, 1047, 1500, W_BELL, 230}};
static const note_t SND_TEST_HORN[] = {{330, 330, 900, W_HORN, 255}};
static const note_t SND_TEST_TRUMPET[] = {{523, 523, 900, W_TRUMPET, 255}};
static void play_sound_id(int id)
{
    switch (id) {
    case 0: play_team(0); break;
    case 1: play_team(1); break;
    case 2: play_win(); break;
    case 3: AUDIO_PLAY(SLOT_EVENT, SND_PAUSE); break;
    case 4: AUDIO_PLAY(SLOT_EVENT, SND_RESET); break;
    case 5: AUDIO_PLAY(SLOT_EVENT, SND_DING); break;
    case 6: AUDIO_PLAY(SLOT_EVENT, SND_DOOM); break;
    case 7: play_blip(SOUNDS_BLIPS - 1); break;
    case 8: AUDIO_PLAY(SLOT_EVENT, s_whistle); break;
    case 9: AUDIO_PLAY(SLOT_EVENT, SND_HORN); break;
    case 10: AUDIO_PLAY(SLOT_EVENT, SND_BATT); break;
    case 11: AUDIO_PLAY(SLOT_EVENT, SND_STARTUP); break;
    case 12: AUDIO_PLAY(SLOT_EVENT, SND_BOOT); break;
    case 13: if (audio_pcm_available()) audio_pcm_start(); break;
    case 14: start_build(3000); break;  // the capture build-up, as for a 3 s, 8 s and 20 s hold
    case 15: start_build(8000); break;
    case 16: start_build(20000); break;
    case 17: stop_build(); break;
    case 18: stop_build(); play_let_go(); break;  // let go early (medieval; nothing in sci-fi)
    case 19: play(sounds_line_alert(s_cfg.sound_set)); break;  // a line: a neighbour's capture opened it
    case 20: play(sounds_line_open(s_cfg.sound_set)); break;   // a line: its count ran out
    case 21: AUDIO_PLAY(SLOT_EVENT, SND_TEST_DRUM); break;     // the instruments on their own, to hear them
    case 22: AUDIO_PLAY(SLOT_EVENT, SND_TEST_SNARE); break;
    case 23: AUDIO_PLAY(SLOT_EVENT, SND_TEST_TIMPANI); break;
    case 24: AUDIO_PLAY(SLOT_EVENT, SND_TEST_BELL); break;
    case 25: AUDIO_PLAY(SLOT_EVENT, SND_TEST_HORN); break;
    case 26: AUDIO_PLAY(SLOT_EVENT, SND_TEST_TRUMPET); break;
    default: break;
    }
}

// ---------------------------------------------------------------- inputs
typedef struct {
    gpio_num_t pin;
    const char *name;
    uint32_t release_ms;      // open this long before a release counts
    bool state;               // debounced pressed
    uint32_t press_ms;        // when the current press started
    uint32_t last_active_ms;  // last time the raw contact was seen closed
} input_t;

enum { IN_FACE1, IN_FACE2, IN_FACE3, IN_BOOT, IN_PEDAL1, IN_PEDAL2, IN_COUNT };
static input_t s_in[IN_COUNT] = {
    {PIN_FACE1, "face1(W)", DEBOUNCE_MS},  {PIN_FACE2, "face2(SE)", DEBOUNCE_MS},
    {PIN_FACE3, "face3(NE)", DEBOUNCE_MS}, {PIN_BOOT, "boot", DEBOUNCE_MS},
    {PIN_PEDAL1, "pedal1", DEBOUNCE_MS},   {PIN_PEDAL2, "pedal2", DEBOUNCE_MS},
};
// The lid: OR of the three face switches. Used for both holds and taps.
static input_t s_face = {GPIO_NUM_NC, "face", DEBOUNCE_MS};

// Press registers on the first closed sample; release only after release_ms
// of continuously open. Returns +1 on press, -1 on release, 0 otherwise.
static int input_update(input_t *in, bool raw, uint32_t now)
{
    if (raw) {
        in->last_active_ms = now;
        if (!in->state) {
            in->state = true;
            in->press_ms = now;
            return 1;
        }
    } else if (in->state && now - in->last_active_ms >= in->release_ms) {
        in->state = false;
        return -1;
    }
    return 0;
}

// Held time measured to the last closed sample, so the debounce tail
// doesn't add time after a real release.
static uint32_t input_held_ms(const input_t *in) { return in->state ? in->last_active_ms - in->press_ms : 0; }

static void inputs_init(void)
{
    uint64_t mask = 0;
    for (int i = 0; i < IN_COUNT; i++) mask |= pin_bit(s_in[i].pin);  // (a board's missing pins: none)
    gpio_config_t io = {
        .pin_bit_mask = mask,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,  // no external pull-ups on any of these
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&io);
}

// ---------------------------------------------------------------- game state
static bool s_running;     // clocks run (for whoever owns it)
static int s_owner = -1;   // -1 uncaptured, 0 team 1, 1 team 2
static int s_winner = -1;  // >= 0: game over
static int32_t s_val[2];   // clock values as shown (ms)
static bool s_fresh = true;  // nothing has happened since the last reset
// Game pause from the page: remembers whether the clocks were running, so a
// game resume puts each button back exactly as it was (running or not).
static bool s_game_paused, s_game_was_running;
// The timeline (defined further down, after the network section). SNAP_ADMIN: a page's own (it says nothing
// of the game; its later events are admin actions).
enum { SNAP_BOOT = 0, SNAP_PERIODIC = 1, SNAP_RESET = 2, SNAP_SETTINGS = 3, SNAP_LINE = 4, SNAP_HOLD_PAUSE = 5, SNAP_REWIND = 6, SNAP_ADMIN = 7 };
static void tl_snapshot(uint8_t cause);
static void tl_hold(bool press, uint32_t held);
static void tl_stage(void);
static void tl_result(uint32_t held);
// A hold under way (pressed while on, not yet let go): what it does is shown and played as it goes, but it's only
// final at its result, so the game state isn't logged until then (snapshots wait too).
static bool s_tl_hold;

static struct {
    bool running;
    bool fresh;
    int owner, winner;
    int32_t val[2];
    bool gp, gp_was;
    uint32_t owned_since;
} s_snap;                  // state when the current hold started

enum { HS_BUILD, HS_CAPTURED, HS_PAUSED, HS_RESET, HS_OFF };
static int s_hold_stage;
static int s_hold_target;  // team the capture will go to (decided at the press, shown during the hold)
static int s_hold_last_sec;
static bool s_build_started;
// A capture's call plays out before the count towards the pause starts: the pause, reset and power-off
// points of this hold move later by its length (0 for a hold that didn't capture). So the call isn't talked over, and
// what comes next is clearly something else. And by the longer of the two teams' calls whichever it was, so buttons
// held together to form a line reach the reset together even with different owners: letting go of the whole stack then
// is a reset on every one. (One that couldn't capture, by a line's rule, a game pause or a win, has no call and is up
// to 1.5 s ahead; the 5 s between the reset and the power-off cover it.)
static uint32_t s_hold_shift;
#define CAPTURE_DARK_MS 100  // at the capture the ring and displays go dark this long: "done", then the new owner
// This hold started during a game pause: no capture. Held to the pause point it
// releases the button from the game pause into a regular pause, so BLE is never needed.
static bool s_hold_gp;
static bool s_off_warn_started;
static bool s_lid_off_request;  // held to the power-off point; the main loop turns it off

static bool s_press_woke;  // this press brought it back from auto-off
static int s_taps;
static uint32_t s_last_tap_ms;
static uint32_t s_batt_until, s_ident_until;
static uint32_t s_ident_from;  // local ms the identify started (its flashes count from here)
static uint32_t s_ident_at, s_ident_len;  // a start waiting for its network time (s_ident_len 0: none)
static uint32_t s_win_alarm_until, s_win_next_sound;
static uint32_t s_boot_factory_done, s_boot_off_done;
static bool s_boot_off_showing;  // BOOT held towards power-off: displays say "HoLd" "oFF"

static int s_vsys_mv, s_vbus_mv;
static int batt_now_mv(void);  // the battery estimate (see the power section)

// Team colours are picked on a screen, where the channels are gamma-encoded (sRGB): 128 looks about
// half as bright as 255. A WS2812 is linear in current, so sent as they are, the weaker channel
// comes out far too strong (255/128/0 is meant as yellow and showed green, purple went
// pinkish white). Decoded with the screen's curve first, the mix gets much closer to the picker (these
// LEDs' own primaries still differ: see the defaults in config.c). The
// brightness setting is applied afterwards, separately, so this changes only the mix.
static uint8_t s_gamma[256];
static void gamma_init(void)
{
    for (int i = 0; i < 256; i++) s_gamma[i] = (uint8_t)(255.0f * powf(i / 255.0f, 2.2f) + 0.5f);
}
static rgb_t team_colour(int t)
{
    return (rgb_t){s_gamma[s_cfg.colour[t][0]], s_gamma[s_cfg.colour[t][1]], s_gamma[s_cfg.colour[t][2]]};
}
// A hold in a line that waits for the one beside it (LINE_PDX_NEVER) builds up more slowly: how far it has got, as ms of
// a normal hold, and how much later than usual it captured (or was locked out), which moves the later stages too.
static bool s_hold_slow;
static float s_hold_prog, s_hold_rate;
static uint32_t s_hold_prog_at, s_hold_late;
static uint32_t s_hold_len;               // how long this hold is expected to take to the capture, as things stand
static uint32_t s_build_len, s_build_at;  // the hold the build-up playing was made for (0: none yet), and when it started
static uint32_t hold_capture_ms(void) { return s_cfg.hold_ms + s_hold_late; }
static uint32_t hold_count_ms(void) { return hold_capture_ms() + s_hold_shift; }  // the count to the pause starts
static uint32_t hold_pause_ms(void) { return hold_count_ms() + PAUSE_EXTRA_MS; }
static uint32_t hold_reset_ms(void) { return hold_count_ms() + RESET_EXTRA_MS; }
static uint32_t hold_off_ms(void) { return hold_count_ms() + OFF_EXTRA_MS; }
static uint32_t hold_off_warn_ms(void) { return hold_reset_ms() + OFF_WARN_DELAY; }
// The mode the game runs in: the button's own setting (s_cfg.mode), except in a line, which is teams-only (a line
// tracks position along it, not time). The setting itself stays as it is while in a line. The distance mode's game
// is teams-only too (only its displays and team LEDs differ: render_displays, render_leds).
static bool in_line(void);
static void game_reset(uint32_t now);
static void game_set_back(uint32_t now);
static uint8_t mode_game(uint8_t m) { return m == MODE_DISTANCE ? MODE_TEAMS : m; }
static uint8_t game_mode(void) { return in_line() ? MODE_TEAMS : mode_game(s_cfg.mode); }
static bool distance_mode(void) { return s_cfg.mode == MODE_DISTANCE; }  // (in a line too)
static bool has_clock(int t)
{
    (void)t;
    return game_mode() != MODE_TEAMS;
}
// One timer: a single shared clock, kept in both s_val slots (so the page, set time and
// the pause undo need no special case) with duration_ms[0] as its length.
static int32_t duration(int t) { return (int32_t)s_cfg.duration_ms[game_mode() == MODE_ONE_TIMER ? 0 : t]; }
static void share_clock(int from)
{
    if (game_mode() == MODE_ONE_TIMER) s_val[1 - from] = s_val[from];
}
// ms until team t wins on its clock, or -1 if it can't.
static int32_t to_win_ms(int t)
{
    if (!has_clock(t)) return -1;
    if (!s_cfg.count_up) return s_val[t];
    return duration(t) ? duration(t) - s_val[t] : -1;
}

static const char *state_name(void)
{
    if (s_winner >= 0) return "won";
    if (s_running) return "running";
    return s_owner >= 0 ? "paused" : "idle";
}

// Uncaptured: the team the next press goes for. Every press that doesn't
// capture flips it, so "that's the wrong colour, let go, press again" works.
// -1 = not decided yet (use the first-capture setting).
static int s_next_pick = -1;
// Who the next capture goes to (-1 = random, decided at the press).
// ---------------------------------------------------------------- lines (tug-of-war, forge-a-path)
// See design/lines-timeline.md and design/event-sync.md. A button in a line has the line's id (shared by its
// buttons) and the members in order; its place is where it is in that list. Whether a team may capture it
// depends on its neighbours' owners and when they changed (the retake and advance times), from their events.
// Lenient: a neighbour never heard from doesn't block.
#define LINE_MEMBERS 24  // members
typedef struct __attribute__((packed)) {
    uint16_t id;         // 0 = not in a line
    uint8_t index;       // 1..n: where this button is in members (worked out from them)
    uint8_t n;
    uint8_t type;        // bits 0-3 LINE_TUG, LINE_FORGE; bits 4-5 LINE_PDX_* (from 2026-12-25; 0 before)
    uint8_t ends;        // low nibble: the team beyond index 1 (0 none, 1, 2); high nibble: beyond index n
    uint16_t retake_s;   // a node just captured can't be taken back for this long
    uint16_t advance_s;  // a node can't be taken for this long after the neighbour that opens it was captured
    uint8_t prev_mode;   // this button's mode when it joined (until 2026-12-20 the line set the mode setting to teams-only
                         // and this put it back; now the setting isn't changed: read only to undo that once, at the start)
    uint8_t start;       // its team after a reset while in the line (0 uncaptured, 1, 2); its own setting is kept
    uint16_t members[LINE_MEMBERS];  // node ids, in order
} line_t;
enum { LINE_TUG = 0, LINE_FORGE = 1 };
// Two neighbours held at once, each coming from the other (a paradox if both capture): what a hold does when the
// other one gets there first. NEVER: hearing of a hold beside it that will finish before it, it waits for that one's
// result, its build-up slowed down meanwhile, so only one of them captures as long as events take less than a hold to
// arrive. HEARD: it stops when it hears the other has captured. ALLOW: a hold that could capture when it was pressed does.
enum { LINE_PDX_NEVER = 0, LINE_PDX_HEARD = 1, LINE_PDX_ALLOW = 2 };
#define LINE_RETAKE_S      3      // defaults
#define LINE_ADVANCE_S     5
#define LINE_JOIN_SHOW_MS  15000  // "LinE" on joining, with the sweep down the line. Taps don't end it: buttons are
                                  // usually stacked and pushed together to form one, and get tapped by accident
#define LINE_TAP_SHOW_MS   2000   // the same on a quadruple tap
#define NEED_SHOW_MS       2000   // "nEEd" after a denied press
#define DENIED_FLASH_MS    150
#define FORM_WINDOW_MS     1250   // presses this close together (one after another) are a group
#define FORM_SPAN_MS       90000  // presses further than this from this button's aren't looked at
static line_t s_line;
static uint32_t s_owned_since;  // local ms the owner changed, moved on while not running (game time; sent as
                                // network ms; 0 = unknown: no lockout)
static int s_owned_last = -2;
static uint32_t s_line_show_until, s_line_sweep_until, s_need_until, s_denied_flash_until;
static int s_need;              // the node to take first, after a denied press (-1: none)
static bool s_denied;           // this press can't capture (a line's rule)
static bool s_line_soon[2];    // per team: in the last LINE_SOON_MS of a count
static int s_line_seen[2] = {-1, -1};  // per team: 0 can't take it, 1 counting down, 2 can (-1 not yet looked)
static uint32_t net_now(void) { return (uint32_t)mesh_net_ms64(); }
// Network time only says when, as how long before now; it jumps when it syncs. So what a button keeps track
// of (a lockout, a hold) is in its own ms: a network stamp is turned into "that long ago by this button's
// clock", and back into a network stamp only to be sent.
static uint32_t now_ms(void);
static uint32_t local_of_net64(int64_t stamp)
{
    int64_t age = mesh_net_ms64() - stamp;
    return now_ms() - (uint32_t)(age > 0 ? (age > 0x7FFFFFFF ? 0x7FFFFFFF : age) : 0);
}
static uint32_t local_of_net(uint32_t stamp)
{
    int32_t age = (int32_t)(net_now() - stamp);
    return now_ms() - (uint32_t)(age > 0 ? age : 0);
}
static uint32_t net_of_local(uint32_t local) { return net_now() - (now_ms() - local); }
static bool in_line(void) { return s_line.id && s_line.n && s_line.index >= 1 && s_line.index <= s_line.n; }
static bool line_joining(uint32_t now) { return (int32_t)(s_line_sweep_until - now) > 0; }  // the display from joining
// (Not over a real hold: what that does is shown. It's back after it, if there's time left.)
static bool line_showing(uint32_t now)
{
    return (int32_t)(s_line_show_until - now) > 0 && !(s_face.state && input_held_ms(&s_face) >= TAP_MAX_MS);
}
static bool need_showing(uint32_t now) { return (int32_t)(s_need_until - now) > 0; }

// A line's identity: a letter and one or two colours, both from its id, so they're the same on every button (and
// in the page: docs/index.html, LINE_KINDS). The letters are the ones that read well on 7 segments; the colours are
// six, alone or in pairs that can be told apart (not red with orange, nor blue with cyan). A pair has no order: there's
// no blue and red as well as red and blue. The single colours are on the letters they start with (L: light).
// LED values as sent (no gamma), picked for these LEDs: green far brighter than red and blue, blue
// towards cyan; nothing near the team purple and yellow, and no pink (it looks white).
#define L_RED    {255, 0, 0}
#define L_ORANGE {255, 24, 0}
#define L_GREEN  {0, 110, 0}
#define L_CYAN   {0, 110, 130}
#define L_BLUE   {0, 0, 255}
#define L_WHITE  {255, 140, 200}
#define LINE_KINDS 19
typedef struct {
    char letter;
    rgb_t c[2];  // the same twice for a single colour
} line_kind_t;
static const line_kind_t LINE_KIND[LINE_KINDS] = {
    {'A', {L_RED, L_BLUE}},     {'b', {L_BLUE, L_BLUE}},     {'c', {L_CYAN, L_CYAN}},   {'d', {L_RED, L_GREEN}},
    {'E', {L_RED, L_CYAN}},     {'F', {L_RED, L_WHITE}},     {'G', {L_GREEN, L_GREEN}}, {'h', {L_ORANGE, L_BLUE}},
    {'i', {L_ORANGE, L_GREEN}}, {'J', {L_ORANGE, L_CYAN}},   {'L', {L_WHITE, L_WHITE}}, {'n', {L_ORANGE, L_WHITE}},
    {'o', {L_ORANGE, L_ORANGE}}, {'P', {L_BLUE, L_GREEN}},   {'Q', {L_BLUE, L_WHITE}},  {'r', {L_RED, L_RED}},
    {'t', {L_GREEN, L_CYAN}},   {'U', {L_GREEN, L_WHITE}},   {'Y', {L_CYAN, L_WHITE}},
};
// Which one: murmur3's finaliser over the id (the id alone, mod the count, kept giving the same few).
static int line_kind(uint16_t id)
{
    uint32_t x = id;
    x ^= x >> 16;
    x *= 0x85ebca6bu;
    x ^= x >> 13;
    x *= 0xc2b2ae35u;
    x ^= x >> 16;
    return (int)(x % LINE_KINDS);
}
static char line_letter(uint16_t id) { return LINE_KIND[line_kind(id)].letter; }
static rgb_t line_colour(uint16_t id, int half) { return LINE_KIND[line_kind(id)].c[half]; }  // 0 the top, 1 the bottom
// The half a ring LED is in (clockwise from north): NW, N, NE the top, by DISP1 and LED1; SE, S, SW the bottom, by
// DISP2 and LED2. The page's dots are the same way up.
static int ring_half(int i) { return (i + 1) % 6 / 3; }
static void sort_ids(uint16_t *ids, int n)
{
    for (int a = 1; a < n; a++)
        for (int b = a; b > 0 && ids[b - 1] > ids[b]; b--) {
            uint16_t t = ids[b];
            ids[b] = ids[b - 1];
            ids[b - 1] = t;
        }
}
static uint16_t line_id_of(const uint16_t *ids, int n)
{
    uint16_t id = (uint16_t)esp_rom_crc32_le(0x4C696E65u, (const uint8_t *)ids, (uint32_t)(n * sizeof ids[0]));
    return id ? id : 1;
}

// ---- other buttons, from their events
// What this button needs to know about the others, kept up to date from their events as they arrive (and from
// the log at the start): for the line rules, a neighbour's owner and when it changed; for forming a line, every
// button's latest hold (press time, stage reached, its result) and its forming proposal. Network times, moved on
// by the button's own time jumps (EV_JUMP), as the page places them. This button is in here too, from its own events.
#define PEERS_MAX 24
enum { HOLD_NONE = 0, HOLD_HELD = 1, HOLD_DONE = 2 };
// A hold's result (EV_RESULT): what it did. ABANDONED: the button restarted while it was held.
enum { RES_NOTHING = 0, RES_CAPTURE = 1, RES_PAUSE = 2, RES_RESET = 3, RES_OFF = 4, RES_ABANDONED = 5 };
typedef struct {
    uint16_t id;          // 0: free
    bool admin;           // a page (its events are admin actions)
    bool known;           // its game state is known (a snapshot came)
    int8_t owner, winner;
    bool running;
    int64_t owned_t;      // network ms the owner changed, moved on while it wasn't running (0: unknown)
    int64_t stopped_t;    // not running since (network ms; 0: running)
    int64_t press_t;      // its latest press (0: none)
    uint8_t hold, stage, result;
    int8_t press_team;    // that press: the team it's for, and whether it can capture (no line, game pause or win
    bool press_no;        // in the way, then or since)
    uint32_t stage_ms;    // local ms its latest stage came in
    uint16_t hold_ms;     // its hold to capture (its settings; 0: not known)
    // The hold this button's forming is about (while s_form.on: its latest press from before this button let go;
    // later presses, captures in the game, don't change it).
    int64_t ep_t;
    uint8_t ep_hold, ep_result;
    uint16_t line_id;     // the line it's in (0: none)
    uint16_t left_id;     // the line it was in before that, and when it left it (network ms)
    int64_t left_t;
    int64_t prop_t;       // its latest forming proposal (0: none), and what it proposed
    uint16_t prop_id;
    uint8_t prop_n;
    bool prop_final;      // its proposal was confirmed by it (EV_CONFIRM): the list is the line, as it is
    bool conf_new;        // a confirm came in that hasn't been looked at yet
    int64_t conf_t;
    uint16_t prop[LINE_MEMBERS];
    int64_t last_t;       // its newest event
} peer_t;
static peer_t s_peers[PEERS_MAX];
static peer_t *peer_find(uint16_t id)
{
    for (int i = 0; i < PEERS_MAX; i++)
        if (s_peers[i].id == id) return &s_peers[i];
    return NULL;
}
static peer_t *peer_get(uint16_t id)
{
    peer_t *p = peer_find(id);
    if (p) return p;
    int pick = 0;  // free, or the one quiet longest (a page first)
    for (int i = 0; i < PEERS_MAX; i++) {
        peer_t *q = &s_peers[i];
        if (!q->id) {
            pick = i;
            break;
        }
        peer_t *b = &s_peers[pick];
        if ((q->admin && !b->admin) || (q->admin == b->admin && q->last_t < b->last_t)) pick = i;
    }
    p = &s_peers[pick];
    memset(p, 0, sizeof *p);
    p->id = id;
    p->owner = p->winner = -1;
    return p;
}
static int64_t peer_owned(const peer_t *p)  // the owner-changed stamp as of now (0: unknown)
{
    if (!p->owned_t) return 0;
    return p->owned_t + (p->stopped_t ? mesh_net_ms64() - p->stopped_t : 0);
}
static void peer_run(peer_t *p, bool run, int64_t t)
{
    if (run == p->running) return;
    if (!run) p->stopped_t = t;
    else if (p->stopped_t) {
        if (p->owned_t) p->owned_t += t - p->stopped_t;
        p->stopped_t = 0;
    }
    p->running = run;
}

// The team a button has just captured for, while it's still held (its capture point reached, its result not in yet),
// or -1. Not for long: the stage is over by the pause, and a button that stopped there says nothing more.
#define HOLD_TAKEN_MS 10000
static int peer_taking(const peer_t *p)
{
    if (p->hold != HOLD_HELD || p->stage != HS_CAPTURED || p->press_no) return -1;
    return now_ms() - p->stage_ms < HOLD_TAKEN_MS ? p->press_team : -1;
}

// The team a button being held will capture for before my_end (network ms, this button's own hold; equal: the lower id
// first), or -1. Both ends work it out from the same two press events, so they agree on who's first. *end: when. Given up
// on LINE_WAIT_MS after that with nothing heard: long enough for the news to come, short enough that the slowed
// build-up doesn't drag (3 s until 2026-12-29).
#define LINE_WAIT_MS 2000
static int peer_will_take(const peer_t *p, int64_t my_end, int64_t *end)
{
    if (p->hold != HOLD_HELD || p->stage != HS_BUILD || p->press_no) return -1;
    *end = p->press_t + (p->hold_ms ? p->hold_ms : s_cfg.hold_ms);
    if (*end > my_end || (*end == my_end && p->id > mesh_id()) || mesh_net_ms64() >= *end + LINE_WAIT_MS) return -1;
    return p->press_team;
}

typedef struct {
    bool found, since_known;
    int owner;
    uint32_t since;  // local ms
} line_node_t;
static line_node_t line_node(int idx)
{
    line_node_t r = {0};
    if (idx == s_line.index) return (line_node_t){true, true, s_owner, s_owned_since};
    if (idx < 1 || idx > s_line.n) return r;
    const peer_t *p = peer_find(s_line.members[idx - 1]);
    if (!p || !p->known) return r;
    r.found = true;
    r.owner = p->owner;
    int64_t o = peer_owned(p);
    r.since_known = true;
    r.since = o ? local_of_net64(o) | 1 : 0;
    return r;
}
static int line_end_team(int side)
{
    int e = side < 0 ? (s_line.ends & 15) : (s_line.ends >> 4);
    return e == 1 || e == 2 ? e - 1 : -1;
}
// Can team take this button? enabled: a neighbour (or the end beyond it) is theirs, so it can, now or once
// wait_ms has passed (the advance time from that neighbour's capture, and the retake time from this one's).
// need: the node they need first (-1 none).
typedef struct {
    bool enabled;
    int32_t wait_ms;
    int need;
} line_rule_t;
static int line_need(int team);
static line_rule_t line_rule(int team, uint32_t now)  // now: local ms
{
    line_rule_t r = {false, 0, -1};
    if (s_owner == team || ((s_line.type & 15) == LINE_FORGE && s_owner >= 0)) return r;
    int32_t wait = INT32_MAX;
    for (int side = -1; side <= 1; side += 2) {
        int idx = s_line.index + side;
        int32_t w = 0;
        if (idx < 1 || idx > s_line.n) {
            if (line_end_team(side) != team) continue;
        } else {
            line_node_t nd = line_node(idx);
            if (nd.found && nd.owner != team) continue;
            if (nd.found && nd.since_known && nd.since) w = (int32_t)(nd.since + s_line.advance_s * 1000u - now);
        }
        r.enabled = true;
        if (w < wait) wait = w;
    }
    if (!r.enabled) {
        r.need = line_need(team);
        return r;
    }
    if (s_owner >= 0 && s_owned_since) {
        int32_t w = (int32_t)(s_owned_since + s_line.retake_s * 1000u - now);
        if (w > wait) wait = w;
    }
    r.wait_ms = wait > 0 ? wait : 0;
    return r;
}

// A hold that could capture when it was pressed: has a neighbour's capture since taken away what let it? Only whether
// team still owns a node beside this one, not the counts: a press is allowed at the end of a count, and the clocks
// agreeing better a moment later mustn't take it back. A neighbour still held past its capture point counts as
// captured already, though its capture event only comes when it's let go. MAYBE (with my_end, LINE_PDX_NEVER): it will
// have, if the holds beside it that finish before my_end do capture; *until (network ms): how long to wait for them.
enum { LOST_NO, LOST_MAYBE, LOST_YES };
static int line_lost(int team, int64_t my_end, int64_t *until)
{
    bool maybe = false;
    *until = 0;
    for (int side = -1; side <= 1; side += 2) {
        int idx = s_line.index + side;
        if (idx < 1 || idx > s_line.n) {
            if (line_end_team(side) == team) return LOST_NO;
            continue;
        }
        line_node_t nd = line_node(idx);
        if (!nd.found) return LOST_NO;  // (never heard from: doesn't block)
        const peer_t *p = peer_find(s_line.members[idx - 1]);
        int taking = p ? peer_taking(p) : -1;
        if ((taking >= 0 ? taking : nd.owner) != team) continue;
        int64_t end;
        int will = p && my_end ? peer_will_take(p, my_end, &end) : -1;
        if (will < 0 || will == team) return LOST_NO;
        maybe = true;
        if (end + LINE_WAIT_MS > *until) *until = end + LINE_WAIT_MS;
    }
    return maybe ? LOST_MAYBE : LOST_YES;
}
// The node team has to take first to get to this one: the next one towards its end (-1: it has no end).
static int line_need(int team)
{
    return line_end_team(-1) == team ? s_line.index - 1 : line_end_team(1) == team ? s_line.index + 1 : -1;
}

static void apply_config(const config_t *in, uint32_t now);
static bool powered_on(void);  // (s_pwr == PWR_ON; declared further down)
static void tl_line(void);
static void tl_propose(uint16_t id, const uint16_t *ids, int n);
static void tl_confirm(void);
static bool line_same(const line_t *a, const line_t *b)
{
    return a->id == b->id && a->n == b->n && a->type == b->type && a->ends == b->ends && a->retake_s == b->retake_s &&
           a->advance_s == b->advance_s && memcmp(a->members, b->members, a->n * sizeof a->members[0]) == 0;
}
// Into a line (or a different place in one, or the same with other settings). owner: -1 as it is, 0 / 1 a team,
// 2 uncaptured. False if this button isn't in its members.
static bool line_join(const line_t *in, int owner, uint32_t now)
{
    line_t l = *in;
    if (l.n > LINE_MEMBERS) l.n = LINE_MEMBERS;
    l.index = 0;
    for (int k = 0; k < l.n; k++)
        if (l.members[k] == mesh_id()) l.index = (uint8_t)(k + 1);
    if (!l.id || !l.index) return false;
    bool was = in_line();
    l.prev_mode = was ? s_line.prev_mode : s_cfg.mode;
    l.start = owner == 2 ? 0 : owner >= 0 ? (uint8_t)(owner + 1) : was ? s_line.start : 0;
    bool moved = !was || l.id != s_line.id || l.index != s_line.index || l.n != s_line.n;
    if (was && line_same(&l, &s_line) && l.start == s_line.start && owner < 0) return true;  // nothing new
    s_line = l;
    config_blob_save("line2", &s_line, sizeof s_line);
    // Teams-only from now (game_mode), the mode setting kept: a change of how the game runs resets it, as a mode
    // change in the settings would.
    if (!was && mode_game(s_cfg.mode) != MODE_TEAMS) game_set_back(now);
    int was_owner = s_owner;
    if (owner == 2) {
        s_owner = -1;
        s_running = false;
    } else if (owner >= 0) {
        s_owner = owner;
        s_running = true;
        s_fresh = false;
    }
    // An owner set by an admin: open at once, no retake or advance count (which capture would it count
    // from?). An owner kept as it was keeps its count.
    if (s_owner != was_owner) {
        s_owned_last = s_owner;
        s_owned_since = 0;
    }
    s_line_seen[0] = s_line_seen[1] = -1;  // (no alert or bell for what a reorganising changed)
    if (moved) s_line_show_until = s_line_sweep_until = now + LINE_JOIN_SHOW_MS;
    tl_snapshot(SNAP_LINE);
    ESP_LOGI(TAG, "line %c (%04X): %d of %d, owner team %d", line_letter(s_line.id), s_line.id, s_line.index, s_line.n, s_owner + 1);
    return true;
}
static void line_leave(uint32_t now)
{
    if (!in_line()) return;
    memset(&s_line, 0, sizeof s_line);
    config_blob_save("line2", &s_line, sizeof s_line);
    if (mode_game(s_cfg.mode) != MODE_TEAMS) game_set_back(now);  // (back to its own mode, which the line never changed)
    s_line_show_until = now + LINE_TAP_SHOW_MS;
    s_line_sweep_until = now;
    tl_snapshot(SNAP_LINE);
    ESP_LOGI(TAG, "left the line");
}

// A neighbour's capture that opens this button (or starts its count): a brief alert, since this one
// played nothing; the count running out: a bell. Its own capture has its own sounds.
// The same moments wake it from auto-off and keep it on (as a press does): opened by a neighbour, a count's last
// LINE_SOON_MS, and the count running out. Once each, not for as long as they last, so a line that's been left
// stopped doesn't keep its buttons on.
#define LINE_SOON_MS 61000
static void activity(uint32_t now);
static void line_wake(uint32_t now);
static void line_watch(uint32_t now)
{
    static uint32_t next;
    if ((int32_t)(now - next) < 0) return;
    next = now + 100;
    // (now: local ms)
    bool own = s_owned_since && now - s_owned_since < 3000;  // (just captured here)
    for (int t = 0; t < 2; t++) {
        line_rule_t r = line_rule(t, now);
        int st = !r.enabled ? 0 : r.wait_ms > 0 ? 1 : 2;
        int was = s_line_seen[t];
        s_line_seen[t] = st;
        bool soon = st == 1 && r.wait_ms <= LINE_SOON_MS;
        if (was >= 0 && !own && ((soon && !s_line_soon[t]) || (st > was && st > 0))) line_wake(now);
        s_line_soon[t] = soon;
        if (was < 0 || st == was || own) continue;
        if (was == 0) play(sounds_line_alert(s_cfg.sound_set));
        else if (was == 1 && st == 2) play(sounds_line_open(s_cfg.sound_set));
    }
}

// ---- forming a line by holding
// Every button works out the same answer from the same hold events, so none is in charge and none has to be
// reachable (design/event-sync.md, "Lines"). Buttons whose presses started close together (each within
// FORM_WINDOW_MS of the one before, by their network times) are a group; a member still held counts in, one whose
// result is a reset is confirmed, any other result drops it out. A late event changes the group whenever it
// comes, and every member works out the same new line.
// The line's id stays put once formed: at its reset each member proposes one (the group it saw, in node-id order,
// the id from those); the earliest proposal from the group wins (then the lower id), and members it
// didn't have (heard of later) go on the end. So a late member joins the line that's there, as the same line.
// Then it's made final: the winning proposer confirms the line as it has it, latecomers included, at the end of
// its "LinE" display (FORM_CONFIRM_MS), and every member takes that list as it is, whenever it comes. Without a
// confirm (the proposer went out of range), each closes its forming FORM_CLOSE_MS after its own reset. After
// that, joining is the page's Lines.
#define FORM_CONFIRM_MS LINE_JOIN_SHOW_MS
#define FORM_CLOSE_MS   30000
static struct {
    bool on;          // since this button's hold ended in a reset (until the line's confirm, FORM_CLOSE_MS, its next
                      // reset or an admin's line)
    bool proposed, confirmed;
    bool dirty;       // a hold or forming event came in: work it out again
    int64_t until;    // network ms this button let go: presses after it aren't in its group
    uint32_t at;      // local ms it let go
    uint16_t winner;  // whose proposal is winning (0: none yet)
} s_form;
static int64_t s_line_admin_t;  // network ms an admin last set this button's line: confirms from before it are old
static int64_t s_line_set_t;    // network ms a member was last added to this button's line (or it joined another)
static bool ep_counts(const peer_t *p)  // still held, or let go at the reset
{
    if (p->admin || !p->ep_t) return false;
    return p->ep_hold == HOLD_HELD || (p->ep_hold == HOLD_DONE && p->ep_result == RES_RESET);
}
// The group this button's latest press is in: counted are those held (held_only) or held and reset (else).
// Node ids, sorted. 0 if this button has no press.
static int form_group(uint16_t *ids, bool held_only)
{
    const peer_t *me = peer_find(mesh_id());
    if (!me || !(held_only ? me->press_t : me->ep_t)) return 0;
    int64_t mine = held_only ? me->press_t : me->ep_t;
    const peer_t *c[PEERS_MAX];
    int64_t at[PEERS_MAX];
    int n = 0;
    for (int i = 0; i < PEERS_MAX; i++) {
        const peer_t *p = &s_peers[i];
        if (!p->id || p->admin) continue;
        int64_t pt = held_only ? p->press_t : p->ep_t;
        if (!pt) continue;
        int64_t d = pt - mine;
        if (d > FORM_SPAN_MS || d < -FORM_SPAN_MS) continue;
        if (p != me && (held_only ? p->hold != HOLD_HELD : !ep_counts(p))) continue;
        c[n] = p;
        at[n++] = pt;
    }
    // By press time, then split where the gap is more than the window: the run with this button's in it.
    for (int a = 1; a < n; a++)
        for (int b = a; b > 0 && at[b - 1] > at[b]; b--) {
            const peer_t *t = c[b];
            c[b] = c[b - 1];
            c[b - 1] = t;
            int64_t x = at[b];
            at[b] = at[b - 1];
            at[b - 1] = x;
        }
    int k = 0;
    while (c[k] != me) k++;
    int lo = k, hi = k;
    while (lo > 0 && at[lo] - at[lo - 1] <= FORM_WINDOW_MS) lo--;
    while (hi + 1 < n && at[hi + 1] - at[hi] <= FORM_WINDOW_MS) hi++;
    int m = 0;
    for (int i = lo; i <= hi; i++) ids[m++] = c[i]->id;
    sort_ids(ids, m);
    return m;
}
static bool id_in(uint16_t id, const uint16_t *ids, int n)
{
    for (int k = 0; k < n; k++)
        if (ids[k] == id) return true;
    return false;
}
// After a hold-reset, and again whenever a hold or forming event comes in: the line with the others that reset
// with it (numbered in the order above; while nothing has happened since the reset, the first half team 1, the
// rest team 2, a middle one either), or out of any line if it's alone.
static void form_join(uint16_t id, const uint16_t *m, int mn, uint32_t now);
static void form_update(uint32_t now)
{
    s_form.dirty = false;
    uint16_t g[PEERS_MAX];
    int n = form_group(g, false);
    if (n < 2) {
        line_leave(now);
        return;
    }
    if (!s_form.proposed) {
        // The id from the members (every one of them works out the same if they saw the same), stepped on past any
        // line letter used by a button outside this group, so two lines in one network don't share a letter.
        uint16_t id = line_id_of(g, n);
        bool used[LINE_KINDS] = {false};
        for (int i = 0; i < PEERS_MAX; i++) {
            const peer_t *p = &s_peers[i];
            if (p->id && !p->admin && p->line_id && !id_in(p->id, g, n)) used[line_kind(p->line_id)] = true;
        }
        for (int k = 0; k < 500 && used[line_kind(id)]; k++) id = (uint16_t)(id + 1) ? (uint16_t)(id + 1) : 1;
        s_form.proposed = true;
        tl_propose(id, g, n);  // (into this button's own entry too)
    }
    // The winning proposal: the earliest from a member of the group (made since its press), then the lower id.
    const peer_t *w = NULL;
    for (int i = 0; i < PEERS_MAX; i++) {
        const peer_t *p = &s_peers[i];
        if (!p->id || !id_in(p->id, g, n) || p->prop_t <= p->ep_t || !p->prop_n) continue;
        if (!w || p->prop_t < w->prop_t ||
            (p->prop_t == w->prop_t && (p->prop_id < w->prop_id || (p->prop_id == w->prop_id && p->id < w->id)))) w = p;
    }
    if (!w) return;
    s_form.winner = w->id;
    if (w->prop_final) {  // confirmed: the line is that list, as it is
        form_join(w->prop_id, w->prop, w->prop_n, now);
        s_form.on = false;
        return;
    }
    uint16_t m[LINE_MEMBERS];
    int mn = 0;
    for (int k = 0; k < w->prop_n; k++)
        if (id_in(w->prop[k], g, n)) m[mn++] = w->prop[k];
    for (int k = 0; k < n; k++)  // (g is in node-id order)
        if (!id_in(g[k], w->prop, w->prop_n) && mn < LINE_MEMBERS) m[mn++] = g[k];
    form_join(w->prop_id, m, mn, now);
}

// Into the line id with members m (or out of it, if this button isn't one, or it's 1 long).
static void form_join(uint16_t id, const uint16_t *m, int mn, uint32_t now)
{
    line_t l = {.id = id, .type = LINE_TUG, .ends = 1 | 2 << 4, .retake_s = LINE_RETAKE_S, .advance_s = LINE_ADVANCE_S};
    if (in_line() && s_line.id == l.id) {  // (keeps settings an admin may have changed)
        l.type = s_line.type, l.ends = s_line.ends, l.retake_s = s_line.retake_s, l.advance_s = s_line.advance_s;
    }
    for (int k = 0; k < mn && k < LINE_MEMBERS; k++) l.members[l.n++] = m[k];
    if (l.n < 2 || !id_in(mesh_id(), m, mn)) {
        if (!in_line() || s_line.id == id || s_form.on) line_leave(now);
        return;
    }
    int owner = -1;
    if (s_fresh) {  // nothing has happened since the reset: its side of the line
        int index = 0;
        for (int k = 0; k < l.n; k++)
            if (l.members[k] == mesh_id()) index = k + 1;
        owner = index <= l.n / 2 ? 0 : index > (l.n + 1) / 2 ? 1 : (int)(esp_random() & 1);
        if (in_line() && s_line.id == l.id && s_line.index == index && s_line.n == l.n && s_owner >= 0) owner = -1;  // (kept)
    }
    line_join(&l, owner, now);
}

// A member that has gone into another line, or out of any, since it was put in this one is taken out of it: each button
// left does that by itself, from the leaver's own line event, so they all close up the same way. (Until 2026-12-29 it
// stayed in their list, and its owner kept counting as a neighbour's.) Not while forming, and a moment after it left:
// buttons forming a line can be out of one and into the next, or back in the same, within a second or two. The last one
// left is in no line.
#define LINE_GONE_MS 5000
static void line_drop_gone(uint32_t now)
{
    if (!in_line() || s_form.on) return;
    line_t l = s_line;
    l.n = 0;
    for (int k = 0; k < s_line.n; k++) {
        const peer_t *p = peer_find(s_line.members[k]);
        bool gone = p && p->id != mesh_id() && p->left_id == s_line.id && p->line_id != s_line.id && p->left_t > s_line_set_t &&
                    mesh_net_ms64() - p->left_t > LINE_GONE_MS;
        if (gone) ESP_LOGI(TAG, "line %c: %04X has left it", line_letter(s_line.id), p->id);
        else l.members[l.n++] = s_line.members[k];
    }
    if (l.n == s_line.n) return;
    if (l.n < 2) {
        line_leave(now);
        return;
    }
    uint32_t show = s_line_show_until, sweep = s_line_sweep_until;
    line_join(&l, -1, now);
    s_line_show_until = show, s_line_sweep_until = sweep;  // (its new number doesn't cover the game: four taps show it)
}

// Forming's timers: the winning proposer confirms the line at FORM_CONFIRM_MS; without a confirm, forming closes at
// FORM_CLOSE_MS. And a confirm that comes after this button stopped forming (it closed first, or was out of range)
// is still the line, unless an admin has set this button's line since.
static void form_tick(uint32_t now)
{
    if (s_form.on && s_form.proposed) {
        uint32_t age = now - s_form.at;
        if (!s_form.confirmed && age >= FORM_CONFIRM_MS) {
            s_form.confirmed = true;
            if (s_form.winner == mesh_id() && in_line()) {
                tl_confirm();
                s_form.on = false;
            }
        }
        if (s_form.on && age >= FORM_CLOSE_MS) {
            s_form.on = false;
            ESP_LOGI(TAG, "forming closed without a confirm");
        }
    }
    for (int i = 0; i < PEERS_MAX; i++) {
        peer_t *p = &s_peers[i];
        if (!p->conf_new) continue;
        p->conf_new = false;
        if (s_form.on || p->id == mesh_id()) continue;  // (forming: form_update takes it)
        if (!in_line() || s_line.id != p->prop_id || p->conf_t <= s_line_admin_t) continue;
        form_join(p->prop_id, p->prop, p->prop_n, now);
    }
}

static int capture_target(void)
{
    if (s_owner >= 0) return s_running ? 1 - s_owner : s_owner;
    if (in_line()) {  // uncaptured in a line: the team that can take it, if only one can
        uint32_t now = now_ms();
        bool e0 = line_rule(0, now).enabled, e1 = line_rule(1, now).enabled;
        if (e0 != e1) return e0 ? 0 : 1;
    }
    if (s_next_pick >= 0) return s_next_pick;
    return (int)s_cfg.default_capture - 1;
}

// Rough Li-ion state of charge from voltage: 3.3 V = 0 %, 4.2 V = 100 %, with
// the steep middle (most of the energy) around 3.6..3.8 V. Extrapolates past
// both ends, so it can read below 0 % or above 100 %. Under load or while
// charging the terminal voltage is off the open-circuit one, so this is only an estimate.
static int batt_percent(int mv)
{
    static const int16_t T[][2] = {
        {3300, 0}, {3400, 4}, {3500, 9}, {3600, 18}, {3650, 25}, {3700, 35},
        {3750, 45}, {3800, 55}, {3900, 68}, {4000, 80}, {4100, 90}, {4200, 100},
    };
    const int n = sizeof T / sizeof T[0];
    int i = 0;
    while (i < n - 2 && mv > T[i + 1][0]) i++;
    return T[i][1] + (mv - T[i][0]) * (T[i + 1][1] - T[i][1]) / (T[i + 1][0] - T[i][0]);
}

static void tl_reset(void);
static void game_set_back(uint32_t now)  // a reset, for a caller that logs a snapshot next
{
    s_game_paused = false;
    s_next_pick = -1;
    for (int t = 0; t < 2; t++) s_val[t] = s_cfg.count_up ? 0 : duration(t);
    s_winner = -1;
    s_win_alarm_until = now;
    s_owner = in_line() ? (int)s_line.start - 1 : (int)s_cfg.initial_owner - 1;  // (a line keeps its own)
    // Teams only: an initial owner is simply live. With clocks, it waits
    // paused for a start (page or a hold).
    s_running = s_owner >= 0 && game_mode() == MODE_TEAMS;
    s_fresh = true;
    for (int t = 0; t < 2; t++) s_blip_last_sec[t] = -2;
    ESP_LOGI(TAG, "RESET (mode %d, owner %d)", game_mode(), s_owner + 1);
}
static void game_reset(uint32_t now)
{
    game_set_back(now);
    tl_reset();
}

static void activity(uint32_t now);
static bool switched_on(void);  // (the power choice; further down)
static void game_win(int t, uint32_t now)
{
    s_winner = t;
    s_running = false;
    // (Off, counting on from an idle time, or the time away worked out as it comes back: no alarm, then or when it's
    // next turned on. It shows who won.)
    s_win_alarm_until = now + (switched_on() ? WIN_ALARM_MS : 0);
    s_win_next_sound = now;
    activity(now);  // a win is an event: it stays on (lit, the fanfare) for the whole idle time
    ESP_LOGI(TAG, "TEAM %d WINS", t + 1);
}

// After an admin changes a clock: un-win if the winner is no longer at the line.
static void clock_changed(void)
{
    s_fresh = false;
    for (int t = 0; t < 2; t++) {
        if (s_val[t] < 0) s_val[t] = 0;
        if (s_val[t] > 24 * 3600 * 1000) s_val[t] = 24 * 3600 * 1000;
    }
    if (s_winner >= 0 && to_win_ms(s_winner) > 0) {
        s_winner = -1;
        stop_event();
        ESP_LOGI(TAG, "win undone by a clock change (paused)");
    }
}

static void on_face_press(uint32_t now)
{
    s_snap.running = s_running;
    s_snap.fresh = s_fresh;
    s_snap.owner = s_owner;
    s_snap.winner = s_winner;
    s_snap.val[0] = s_val[0];
    s_snap.val[1] = s_val[1];
    s_snap.gp = s_game_paused;
    s_snap.gp_was = s_game_was_running;
    s_snap.owned_since = s_owned_since;
    s_hold_stage = HS_BUILD;
    s_hold_last_sec = 0;
    s_build_started = false;
    s_hold_shift = s_hold_late = 0;
    s_hold_slow = false;
    s_hold_prog = 0;
    s_hold_prog_at = 0;
    s_hold_rate = 1;
    s_hold_len = s_cfg.hold_ms;
    s_build_len = 0;
    s_hold_gp = s_game_paused;
    s_off_warn_started = false;

    if (s_taps > 0 && now - s_last_tap_ms > TAP_GAP_MS) s_taps = 0;
    s_hold_target = capture_target();
    // Random is decided now, so the hold shows the team from the first moment.
    if (s_hold_target < 0) s_hold_target = (int)(esp_random() & 1);
    // In a line, a press its rule doesn't allow: a short "no", and nothing else happens (no build-up, no
    // capture), so it's clearly working but not worth holding. Holding on still pauses and resets as usual, with
    // nothing shown on the way there on purpose. (Seen in play 2026-12-29: with no drum roll, players think it didn't
    // work, let go and press again until they notice. Maybe a voice line for it when the voices are redone.)
    s_denied = false;
    if (in_line() && powered_on() && !s_hold_gp && s_winner < 0) {
        line_rule_t r = line_rule(s_hold_target, now);
        // (a paused button's press goes to its own owner: that's a resume, not a capture, and always allowed)
        if (s_hold_target != s_owner && (!r.enabled || r.wait_ms > 0)) {
            s_denied = true;
            s_denied_flash_until = now + DENIED_FLASH_MS;
            if (!r.enabled) {
                s_need = r.need;
                s_need_until = now + NEED_SHOW_MS;
            }
        }
    }

    audio_pcm_stop();
    AUDIO_PLAY(SLOT_CLICK, SND_CLICK);
    if (s_hold_gp) AUDIO_PLAY(SLOT_EVENT, SND_PAUSE);  // "the game is paused"
    if (s_denied) AUDIO_PLAY(SLOT_EVENT, SND_DENIED);
    tl_hold(true, 0);
    ESP_LOGI(TAG, "face press (%s, owner %d, taps %d, target %d)", state_name(), s_owner + 1, s_taps,
             s_hold_target + 1);
}

// held = first to last contact; the gap to the next tap is measured from the
// last contact too, so the debounce doesn't eat into the hand-off time.
static void on_face_release(uint32_t held)
{
    if (s_hold_stage == HS_BUILD) {
        if (!s_denied) stop_build();  // (locked out part way: its let-down may still be playing, on the same slot)
        if (s_build_started && !s_denied && held >= 150) play_let_go();  // (not for taps)
    }
    if (s_hold_stage == HS_RESET) audio_stop(SLOT_DIAG);  // let go before the power-off
    // Uncaptured and let go before the capture: the next press tries the other team.
    // (Not a tap that only brought it back from auto-off.)
    if (s_hold_stage == HS_BUILD && s_owner < 0 && s_winner < 0 && !s_hold_gp && !(s_press_woke && held < TAP_MAX_MS))
        s_next_pick = 1 - s_hold_target;
    if (held < TAP_MAX_MS) {
        s_taps++;
        s_last_tap_ms = s_face.last_active_ms;
    } else {
        s_taps = 0;
    }
    if (s_hold_stage == HS_RESET) {  // a new forming: every button's hold as it is now is the one it's about
        s_form.on = false;
        for (int i = 0; i < PEERS_MAX; i++) {
            peer_t *p = &s_peers[i];
            p->ep_t = p->press_t, p->ep_hold = p->hold, p->ep_result = p->result;
        }
    }
    tl_result(held);
    if (s_hold_stage == HS_RESET) {  // a reset: a line with the others that reset with it, or out of one
        s_form.on = true;
        s_form.until = mesh_net_ms64();
        s_form.at = now_ms();
        s_form.proposed = s_form.confirmed = false;
        s_form.winner = 0;
        s_form.dirty = true;
    }
    ESP_LOGI(TAG, "face release after %lu ms (taps %d)", (unsigned long)held, s_taps);
}

// While a hold builds up in a line: true if a neighbour's capture has locked it out. Waiting for the result of a hold
// beside it that finishes first, it slows down so as to finish when it would give up on it; once it's heard that that one
// was let go, it catches up to its usual time, or captures at once if that's past. (The ring slows; the sound is
// build_follow's.)
static bool hold_locked_out(uint32_t held)
{
    const uint32_t h1 = s_cfg.hold_ms;
    s_hold_prog = s_hold_slow ? s_hold_prog + (held - s_hold_prog_at) * s_hold_rate : held;
    s_hold_prog_at = held;
    int pdx = s_line.type >> 4 & 3;
    if (!in_line() || s_hold_target == s_owner || pdx == LINE_PDX_ALLOW) return false;
    const peer_t *me = peer_find(mesh_id());
    int64_t until, my_end = pdx == LINE_PDX_NEVER && me && me->hold == HOLD_HELD ? me->press_t + h1 : 0;
    int lost = line_lost(s_hold_target, my_end, &until);
    if (lost == LOST_YES) return true;
    if (lost == LOST_NO && !s_hold_slow) return false;
    s_hold_slow = true;
    float left = h1 - s_hold_prog, ms = held < h1 ? h1 - held : 0;
    if (lost == LOST_MAYBE && until - mesh_net_ms64() > ms) ms = until - mesh_net_ms64();
    if (left <= 0 || ms < 1) s_hold_prog = h1;
    else {
        float r = left / ms;
        if (fabsf(r - s_hold_rate) > 0.02f * s_hold_rate) s_hold_rate = r;
    }
    s_hold_len = ms >= 1 ? held + (uint32_t)ms : held;
    return false;
}

// The build-up is always one made for the hold's length as it's expected to be (s_hold_len), so a hold waiting for the one
// beside it sounds like any hold a second or two longer, and once that one is let go, like a usual one again from there.
// (Until 2026-12-29 the usual one's playback was slowed down: a 3 s one stretched over 6 s has its beats twice as far
// apart as any real one, so it sounded slower than the one for 8 s.)
#define BUILD_CHANGE_MS 60  // not for less than this, nor more often
static void build_follow(uint32_t now, uint32_t held)
{
    if (held >= s_hold_len) return;  // (about to capture)
    uint32_t d = s_hold_len > s_build_len ? s_hold_len - s_build_len : s_build_len - s_hold_len;
    if (s_build_len && (d < BUILD_CHANGE_MS || now - s_build_at < BUILD_CHANGE_MS)) return;
    s_build_len = s_hold_len;
    s_build_at = now;
    play(sounds_build_from(s_cfg.sound_set, s_hold_len, held));
}

static void game_tick(uint32_t now, uint32_t dt);
static void hold_progress(uint32_t now, uint32_t held)
{
    const bool won = s_winner >= 0;

    // The build-up into the capture (the sound set's), made for the whole hold time, so it
    // means the same thing at 3 s or 20 s. (Played below, once it's known whether this hold has to wait.)
    if (s_hold_stage == HS_BUILD && !won && !s_hold_gp && !s_denied && !s_build_started) s_build_started = true;

    // In a line, a neighbour captured while this one was being held, and that was what the team was coming from: the
    // let-down, and no capture (from here on it's a denied press).
    if (s_hold_stage == HS_BUILD && s_build_started && !s_denied && !won && hold_locked_out(held)) {
        s_denied = true;
        s_hold_late = held > s_cfg.hold_ms ? held - s_cfg.hold_ms : 0;
        s_denied_flash_until = now + DENIED_FLASH_MS;
        s_need = line_need(s_hold_target);
        s_need_until = now + NEED_SHOW_MS;
        stop_build();
        if (sounds_let_go(s_cfg.sound_set).count) play_let_go();
        else AUDIO_PLAY(SLOT_EVENT, SND_DENIED);  // (sci-fi has no let-down)
        tl_stage();
        ESP_LOGI(TAG, "locked out at %lu ms: a neighbour was captured", (unsigned long)held);
    }
    if (s_hold_stage == HS_BUILD && s_build_started && !s_denied && !won) build_follow(now, held);

    if (s_hold_stage == HS_BUILD && (s_hold_slow && !s_denied ? s_hold_prog >= s_cfg.hold_ms : held >= hold_capture_ms())) {
        if (s_hold_slow && held > s_cfg.hold_ms) s_hold_late = held - s_cfg.hold_ms;
        s_hold_stage = HS_CAPTURED;
        tl_stage();
        if (!s_denied) stop_build();
        if (s_denied && !won) {
            // (a line said no: nothing at the capture point either)
        } else if (s_hold_gp && !won) {
            AUDIO_PLAY(SLOT_CLICK, SND_DING);  // game paused: no capture, dings towards the release
        } else if (won) {
            if ((int32_t)(s_win_alarm_until - now) > 0) {
                s_win_alarm_until = now;
                stop_event();
                AUDIO_PLAY(SLOT_CLICK, SND_SILENCE);
                ESP_LOGI(TAG, "win alarm silenced");
            } else {
                AUDIO_PLAY(SLOT_CLICK, SND_DING);  // keep the once-a-second rhythm
            }
        } else {
            int team = s_hold_target >= 0 ? s_hold_target : (int)(esp_random() & 1);
            s_next_pick = -1;
            s_owner = team;
            s_running = true;
            s_game_paused = false;
            s_fresh = false;
            sound_t call = sounds_team(s_cfg.sound_set, team);
            play(call);
            // The count to the pause starts after the longer of the two teams' calls, so a hold's pause and
            // reset come at the same moment whichever team it went to.
            uint32_t c0 = sounds_ms(sounds_team(s_cfg.sound_set, 0)), c1 = sounds_ms(sounds_team(s_cfg.sound_set, 1));
            s_hold_shift = c0 > c1 ? c0 : c1;
            ESP_LOGI(TAG, "CAPTURED by team %d", team + 1);
        }
    }
    const uint32_t h1 = hold_capture_ms(), h2 = hold_pause_ms(), h3 = hold_reset_ms();  // (as it turned out)
    if (s_hold_stage == HS_CAPTURED && held >= h2) {
        s_hold_stage = HS_PAUSED;
        if (s_hold_gp && !won) {
            // Release from the game pause into a regular pause: owner and clocks as they are.
            s_game_paused = false;
            s_running = false;
            ESP_LOGI(TAG, "game pause released by a hold, owner team %d", s_owner + 1);
        } else if (!won) {
            // Undo this hold, then pause (the next hold resumes with that owner). Who owns it while paused:
            //   was running or paused -> whoever had it before this hold
            //   was uncaptured        -> the team just picked (pre-set the owner at 10:00)
            s_val[0] = s_snap.val[0];
            s_val[1] = s_snap.val[1];
            s_fresh = s_snap.fresh;
            if (s_snap.owner >= 0) {
                s_owner = s_snap.owner;
                s_owned_since = s_snap.owned_since;  // (its lockout as it was)
                s_owned_last = s_owner;
            }
            s_running = false;
            tl_snapshot(SNAP_HOLD_PAUSE);  // (the owner and clocks went back: simplest said whole; at the result)
            ESP_LOGI(TAG, "PAUSED, owner team %d", s_owner + 1);
        }
        if (!won) AUDIO_PLAY(SLOT_EVENT, SND_PAUSE);  // after a win there is nothing to pause
        tl_stage();
    }
    if (s_hold_stage == HS_PAUSED && held >= h3) {
        s_hold_stage = HS_RESET;
        game_reset(now);
        AUDIO_PLAY(SLOT_EVENT, SND_RESET);
        tl_stage();  // (the line forms at the result: let go now)
    }
    // Still held after the reset: "HoLd" "oFF" with a falling tone, then power off.
    if (s_hold_stage == HS_RESET && held >= hold_off_warn_ms() && !s_off_warn_started) {
        s_off_warn_started = true;
        uint32_t ms = hold_off_ms() > held ? hold_off_ms() - held : 1;
        s_off_warn[0] = (note_t){1200, 300, (uint16_t)ms, W_SQUARE, 150};
        AUDIO_PLAY(SLOT_DIAG, s_off_warn);
    }
    if (s_hold_stage == HS_RESET && held >= hold_off_ms()) {
        // Held on to power off: the pause and the reset on the way never happened. The game goes back to as it was
        // at the press and runs on by the time held (it keeps ticking while off), and the result ("power off") is
        // logged before it goes off, so it reaches the network before the links drop.
        s_hold_stage = HS_OFF;
        s_owner = s_snap.owner;
        s_winner = s_snap.winner;
        s_running = s_snap.running;
        s_fresh = s_snap.fresh;
        s_val[0] = s_snap.val[0];
        s_val[1] = s_snap.val[1];
        s_game_paused = s_snap.gp;
        s_game_was_running = s_snap.gp_was;
        s_owned_since = s_snap.owned_since;
        s_owned_last = s_owner;
        game_tick(now, held);
        tl_result(held);
        s_lid_off_request = true;
        ESP_LOGI(TAG, "lid held to power-off");
    }
    // A sound every second: dings towards pause, doom towards reset. After a capture they count from
    // the end of its call (silent while it plays). After a win: dings all the way to the reset, from the
    // press (nothing to lose). None at the capture or the pause, which have their own.
    uint32_t base = s_hold_shift ? hold_count_ms() : 0;
    int sec = held >= base ? (int)((held - base) / 1000) : 0;
    uint32_t at = base + (uint32_t)sec * 1000;
    if (sec != s_hold_last_sec && sec != 0 && at != h1 && at != hold_pause_ms()) {
        if (won) {
            if (s_hold_stage < HS_RESET) AUDIO_PLAY(SLOT_CLICK, SND_DING);
        } else if (s_hold_stage == HS_CAPTURED) {
            AUDIO_PLAY(SLOT_CLICK, SND_DING);
        } else if (s_hold_stage == HS_PAUSED) {
            AUDIO_PLAY(SLOT_CLICK, SND_DOOM);
        }
    }
    s_hold_last_sec = sec;
}

static void game_tick(uint32_t now, uint32_t dt)
{
    // A line's lockouts count the time it has been owned by its owner while running, like a clock: stopped or
    // game-paused, "owner changed at" moves on with the time, so the count holds. (A rewind sets it as it sets
    // the clocks.)
    if (s_owned_since && !s_running) s_owned_since = (s_owned_since + dt) | 1;
    if (s_running && s_owner >= 0 && s_winner < 0 && has_clock(s_owner)) {
        int t = s_owner;
        if (!s_cfg.count_up) {
            s_val[t] -= (int32_t)dt;
            if (s_val[t] <= 0) {
                s_val[t] = 0;
                game_win(t, now);
            }
        } else {
            s_val[t] += (int32_t)dt;
            if (duration(t) && s_val[t] >= duration(t)) {
                s_val[t] = duration(t);
                game_win(t, now);
            }
        }
        share_clock(t);
    }

    // Win alarm repeats until it times out or a hold silences it.
    if (s_winner >= 0 && (int32_t)(s_win_alarm_until - now) > 0 && (int32_t)(now - s_win_next_sound) >= 0) {
        s_win_next_sound = now + WIN_REPEAT_MS;
        play_win();
    }

    if (!s_face.state && s_taps > 0 && now - s_last_tap_ms > TAP_GAP_MS) {
        // The latest tap code is what shows; 1, 2 or 5+ taps (someone trying again) put it back to normal.
        if (!line_joining(now)) s_line_show_until = s_taps == 4 ? now + LINE_TAP_SHOW_MS : 0;  // "LinE", its place (or "--")
        if (s_taps == 4) {
            s_batt_until = s_need_until = 0;
        } else if (s_taps == 3) {
            s_need_until = 0;
            s_batt_until = now + BATT_TAP_SHOW_MS;
            AUDIO_PLAY(SLOT_EVENT, SND_BATT);
            ESP_LOGI(TAG, "triple tap: VSYS %d mV (~%d %%), VBUS %d mV", s_vsys_mv, batt_percent(batt_now_mv()),
                     s_vbus_mv);
        } else {
            s_need_until = s_batt_until = 0;
        }
        s_taps = 0;
    }
}

static void countdown_blips(void)
{
    for (int t = 0; t < 2; t++) {
        int32_t w = to_win_ms(t);
        int sec = w < 0 ? -1 : (w + 999) / 1000;
        if (s_running && t == s_owner && s_winner < 0 && s_cfg.show_numbers && sec != s_blip_last_sec[t]) {
            for (int i = 0; i < SOUNDS_BLIPS; i++) {
                if (SOUNDS_BLIP_AT[i] == sec) play_blip(i);
            }
        }
        s_blip_last_sec[t] = sec;
    }
}

// ---------------------------------------------------------------- BLE
// Command opcodes (first byte of a write to the command characteristic). Mirrored in docs/index.html (OP) and
// design/ble-protocol.md, "Commands".
enum {
    OP_START = 1,
    OP_PAUSE = 2,
    OP_RESET = 3,
    OP_IDENTIFY = 4,     // [u16 ms] (0 = default) [u32 network ms to start at (identify all: in sync)]
    OP_SET_TIME = 5,     // u8 team, i32 ms (value as shown)
    OP_ADD_TIME = 6,     // u8 team, i32 ms (+/- on the value as shown)
    OP_SET_OWNER = 7,    // i8 owner (-1 uncaptured, 0, 1)
    OP_PLAY_SOUND = 8,   // u8 id [u32 network ms to start at (play all: in sync)]
    OP_STOP_SOUND = 9,
    // 10 was "lock" (removed: a stuck lock was a failure mode)
    OP_SHOW_BATTERY = 11,
    OP_FACTORY_RESET = 12,
    OP_POWER_OFF = 13,
    OP_POWER_ON = 14,
    OP_REBOOT = 15,
    OP_GAME_PAUSE = 16,  // pause, remembering whether it was running
    OP_GAME_RESUME = 17, // undo a game pause (runs again only if it was running)
    OP_FACTORY_OFF = 18, // what a low battery does: deep sleep, no BLE; a lid press or USB wakes it
    // 19 was the awake LED switch; it is a setting now (config_t.awake_led)
    OP_SET_LINE = 20,    // (to every button) u16 id, u8 type, u8 ends, u16 retake s, u16 advance s, u8 n, n x (u16 node, i8 owner:
                         // -1 as is, 0/1, 2 uncaptured): those listed are the line in that order; others in it leave
    OP_RESTORE = 21,     // i8 owner, i8 winner, u8 flags (bit0 runs at the game resume), i32 x2 clocks, u32 ms since the owner changed (0xFFFFFFFF unknown)
    OP_SET_PLACE = 22,   // u8 mode (PLACE_*), u8 flags (PLACE_HAS_POS, PLACE_XY), i32 x, i32 y (cm from the map's origin): kept, logged
    OP_RANGE_AT = 23,    // (was: u32 network ms, a full FTM round then; ignored since ranging runs in slots all the time)
    OP_FTM_OFFSET = 24,  // i16 cm: sets only config_t.ftm_offset_cm (Calibrate), as a settings change
    OP_LOG_ERASE = 25,
    OP_MESH_ON = 27,     // the mesh setting on (config_t.no_mesh), and power on if off; spreads (mesh.c)
    OP_MESH_OFF = 28,    // the mesh setting off: links to other nodes dropped after a moment; the node runs as normal
    OP_USB_DEBUG = 26,   // u8 sub, args: USB serial/JTAG debugging (usb_debug; design/ble-protocol.md); this button only   // the scan log starts again (slog.h: a new epoch; the old is overwritten as it goes round)
    OP_LOADER = 29,      // "LOAD": restart into the update loader (design/update.md); a direct write only, never through the network
};

// Restarts since power-on (they survive resets, not power loss), to spot brown-outs. Wakes from deep
// sleep aren't restarts and don't count. The last restart's reason and LP-timer time are kept with it.
static RTC_NOINIT_ATTR uint32_t s_boot_count;
static RTC_NOINIT_ATTR uint32_t s_boot_check;  // s_boot_count ^ s_restart_reason ^ BOOT_CHECK when valid
static RTC_NOINIT_ATTR uint32_t s_restart_reason;  // esp_reset_reason_t of the last restart
static RTC_NOINIT_ATTR uint64_t s_restart_rtc_us;  // LP timer at the last restart
static uint32_t since_restart_s(void) { return (uint32_t)((esp_rtc_get_time_us() - s_restart_rtc_us) / 1000000u); }
#define BOOT_CHECK 0x5A3CB007u
static uint32_t s_factory_off_at;  // OP_FACTORY_OFF: when to go (0 = not asked)
static uint32_t s_reboot_at;       // OP_REBOOT: when to go (0 = not asked)
static uint32_t s_loader_at;       // OP_LOADER: when to go (0 = not asked)
static uint32_t s_usb_detach_at;   // OP_REBOOT: when to take the USB D+ pull-up off (0 = not asked)
static uint32_t s_usb_attach_at;   // and when to put it back (0 = it is on)
// The reboot command looks like an unplug and replug to the PC: the USB serial/JTAG's D+ pull-up is overridden off
// for USB_REPLUG_MS before the restart, then put back. A restart alone leaves it on, so a PC that marked the port as
// failed (light sleep with "u0": IDF turns the USB pad and its clock off around each light sleep on the C6,
// sleep_console_usj_pad_backup_and_disable) keeps it failed until the cable is replugged; the disconnect makes it
// enumerate the port again. (Turning the pad off instead made no disconnect the PC saw.) No light sleep from the
// command on (s_reboot_lock): a light sleep could reset the block's registers or gate its clock. The restart waits
// for the pull-up to be back.
#define USB_REPLUG_MS 3000  // (out long enough for the PC to take it as unplugged, not a wiggle in the socket)
static esp_pm_lock_handle_t s_reboot_lock;
// On or off the USB bus, as the PC sees it: D+ pulled up, or both lines let go, as with the cable out. D+ has two
// pull-ups, the USB block's and the pad's own (IO_MUX, about 45k, on from reset): with only the first off, a hub's 15k
// pull-down leaves it at about 0.8 V, on the edge of still being there (a "replug" done that way on 2026-12-29 didn't
// bring back a port the PC had given up on; the cable did).
static void usb_bus(bool on)
{
    PERIPH_RCC_ATOMIC() {
        usb_serial_jtag_ll_enable_bus_clock(true);
    }
    REG_CLR_BIT(IO_MUX_GPIO12_REG, FUN_PU);
    REG_CLR_BIT(IO_MUX_GPIO13_REG, FUN_PU);
    // The override's values are the pull bits' own (conf0 dp_pullup, reset value 1): back to D+ pulled up
    // before the override goes, or D+ stays unpulled, through restarts too (a software restart doesn't reset
    // this block: 059A dropped off the bus for good on 2026-12-15 that way, until a power-on).
    const usb_serial_jtag_pull_override_vals_t pulls = {.dp_pu = on};
    usb_serial_jtag_ll_phy_enable_pull_override(&pulls);
    if (on) usb_serial_jtag_ll_phy_disable_pull_override();
}
static void usb_replug(uint32_t now)
{
    if (s_usb_detach_at && (int32_t)(now - s_usb_detach_at) >= 0) {
        s_usb_detach_at = 0;
        usb_bus(false);
        s_usb_attach_at = (now + USB_REPLUG_MS) | 1;
        ESP_LOGW(TAG, "USB: off the bus for %d ms before the restart", USB_REPLUG_MS);
    }
    if (s_usb_attach_at && (int32_t)(now - s_usb_attach_at) >= 0) {
        s_usb_attach_at = 0;
        usb_bus(true);
    }
}
static volatile uint32_t s_slept_us;  // light sleep total (wraps; only differences over a status period are used)
static volatile bool s_awake_led;     // debug: red LED lit while out of light sleep (see pm_init)
static volatile bool s_stat_ident;    // the status LED is showing identify (BOARD_IDENT_ON_STAT_LED): the awake LED keeps off it
static uint8_t s_reset_reason;

typedef struct __attribute__((packed)) {
    uint8_t version;      //  0 PROTO_VERSION
    uint8_t flags;        //  1 bit0 running, 1 won, 2 locked, 3 face held, 4 identifying, 5 usb, 6 clip playing
    int8_t owner;         //  2 -1 uncaptured, 0, 1
    int8_t winner;        //  3 -1 none
    int8_t target;        //  4 next capture (-1 random); while held: the hold's target
    uint8_t hold_stage;   //  5 HS_* while held
    uint16_t held_ms;     //  6
    int32_t time_ms[2];   //  8, 12 clock values as shown
    uint16_t vsys_mv;     // 16
    uint16_t vbus_mv;     // 18
    int16_t batt_pct;     // 20
    uint8_t connections;  // 22
    uint8_t reset_reason; // 23 esp_reset_reason_t of the last restart (9 = brown-out; deep-sleep wakes are not restarts)
    uint32_t uptime_s;    // 24 seconds since the last restart
    uint32_t boots;       // 28 restarts since power-on (counting it)
    uint8_t power;        // 32 0 on, 1 peek, 2 off
    uint8_t flags2;       // 33 bit0 dimmed (idle), bit1 battery low warning, bit2 sparse
    uint16_t batt_mv;     // 34 averaged VSYS while on, last rest reading while off (0 = unknown)
} state_pkt_t;            // 36 bytes
_Static_assert(sizeof(state_pkt_t) == 36, "state_pkt_t layout is part of the BLE protocol");

static void default_name(char *buf, size_t n)
{
    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_BT);
    snprintf(buf, n, "Button-%02X%02X", mac[4], mac[5]);
}

static void apply_name(void)
{
    char name[24];
    if (s_cfg.name[0]) {
        snprintf(name, sizeof name, "%s", s_cfg.name);
    } else {
        default_name(name, sizeof name);
    }
    ble_set_name(name);
}


static void awake_led_set(bool on);
static void volume_apply(void);  // the volume setting, capped while BOOT is held

static bool s_radio;  // BLE and the network started (see radio_start)

// The scan settings (design/trackers.md): scanning for devices runs while the radio is on and not slow
// (on, auto-off), and the reports go out from mesh.c.
static void scan_apply(void)
{
    bool on = s_cfg.scan_flags & CONFIG_SCAN;
    scan_config(on, s_cfg.scan_flags & CONFIG_REPORT, s_cfg.period_ms);  // (the network's period, from version 11)
    ftm_tx_power(s_cfg.wifi_tx_qdbm);
    ftm_config(s_cfg.scan_flags & CONFIG_FTM);
    ftm_sched_put(s_cfg.sched_ms, s_cfg.sched_by, s_cfg.ftm_dir, s_cfg.mesh_phase, s_cfg.period_ms, s_cfg.tracker_periods,
                  s_cfg.mesh_every);
    if (s_radio) ble_set_scan(on);
}

// ---- the radio schedule's settings: the network's, the newest any node has (config_t version 11; ftm.c)
static bool sched_newer(int64_t ms, uint16_t by, int64_t ms0, uint16_t by0) { return ms > ms0 || (ms == ms0 && by > by0); }
static bool sched_same(const config_t *a, const config_t *b)
{
    return a->ftm_dir == b->ftm_dir && a->mesh_phase == b->mesh_phase && a->tracker_periods == b->tracker_periods &&
           a->mesh_every == b->mesh_every && a->period_ms == b->period_ms;
}
static void sched_copy(config_t *to, const config_t *from)
{
    to->ftm_dir = from->ftm_dir, to->mesh_phase = from->mesh_phase, to->tracker_periods = from->tracker_periods;
    to->mesh_every = from->mesh_every, to->period_ms = from->period_ms;
    to->sched_ms = from->sched_ms, to->sched_by = from->sched_by;
}
static void sched_log(const char *how, const config_t *c)
{
    ESP_LOGI(TAG, "radio schedule %s: FTM %s, %u x %u ms tracker periods, mesh scan every %u (%s)", how,
             (const char *[]){"auto", "one way", "both ways"}[c->ftm_dir], c->tracker_periods, c->period_ms, c->mesh_every,
             (const char *[]){"inserted", "in place of FTM", "during the tracker scan"}[c->mesh_phase]);
}
// A settings write (page, or an admin action): its schedule settings count only as an edit of this node's own (its
// own stamp: the page's copy was up to date), then stamped now; or as they are when stamped newer; otherwise this
// node's are kept (a page's stale copy doesn't put an older schedule back).
static void sched_from_write(config_t *c, const config_t *old)
{
    if (c->sched_ms == old->sched_ms && c->sched_by == old->sched_by) {
        if (sched_same(c, old)) return;
        int64_t net = mesh_net_ms64();
        c->sched_ms = net > old->sched_ms ? net : old->sched_ms + 1;
        c->sched_by = mesh_id();
        sched_log("set here", c);
    } else if (!sched_newer(c->sched_ms, c->sched_by, old->sched_ms, old->sched_by)) {
        sched_copy(c, old);
    }
}
static config_t s_sched_heard;   // a newer schedule from another node's settings, to adopt (s_sched_adopt)
static bool s_sched_adopt;

// The mesh in use: the setting, overruled by a line (lines need the mesh). Each pass, and at once where it matters.
static void mesh_setting_update(void)
{
    bool on = !s_cfg.no_mesh || in_line();
    mesh_set_mesh(on);
    ble_set_mesh(on);
}

static void apply_config(const config_t *in, uint32_t now)
{
    config_t old = s_cfg;
    s_cfg = *in;
    config_sanitise(&s_cfg);
    sched_from_write(&s_cfg, &old);
    config_save(&s_cfg);
    // (In a line the game is teams-only whatever the mode setting: changing it there changes nothing yet.)
    // (Teams only and distance run the same game: between them, nothing to reset.)
    bool structural = (!in_line() && mode_game(old.mode) != mode_game(s_cfg.mode)) || old.count_up != s_cfg.count_up;
    // Before anything has happened, new durations / initial owner apply at
    // once; mid-game they wait for the next reset (or use set time).
    if (structural || s_fresh) game_set_back(now);  // (in the snapshot below)
    if (strcmp(old.name, s_cfg.name) != 0) apply_name();
    volume_apply();
    synth_set_plain_gain(medieval() ? PLAIN_GAIN_MEDIEVAL : 256);
    awake_led_set(s_cfg.awake_led);
    scan_apply();
    mesh_setting_update();
    ble_publish_config(&s_cfg, sizeof s_cfg);
    tl_snapshot(SNAP_SETTINGS);  // (and the settings after it)
    ESP_LOGI(TAG, "settings: mode %d, hold %u ms, %s, numbers %s, durations %lu/%lu s, volume %d, leds %d",
             s_cfg.mode, s_cfg.hold_ms, s_cfg.count_up ? "up" : "down", s_cfg.show_numbers ? "shown" : "hidden",
             (unsigned long)(s_cfg.duration_ms[0] / 1000), (unsigned long)(s_cfg.duration_ms[1] / 1000), s_cfg.volume,
             s_cfg.led_level);
}

static bool any_face_raw(void)
{
    return pin_low(PIN_FACE1) || pin_low(PIN_FACE2) || pin_low(PIN_FACE3);
}
// At a start, before the main loop reads the switches: wait up to ms for the lid to be pressed, or let go
// (open for DEBOUNCE_MS). False if it didn't happen.
static bool lid_wait(bool pressed, uint32_t ms)
{
    int open = 0;
    for (uint32_t t = 0; t < ms; t += 10) {
        bool down = any_face_raw();
        open = down ? 0 : open + 10;
        if (pressed ? down : open >= DEBOUNCE_MS) return true;
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    return false;
}

// ---------------------------------------------------------------- power
// See design/power-lifecycle.md for the whole picture.
// ON    everything powered; the CPU light-sleeps between loop passes (up to 63 ms) when nothing is happening.
// AUTO  auto-off after an idle time: dark (PWR_EN low), but still in the game (clocks tick) and in
//       the network exactly as when on. A tap or any command is back on at once, as if it had stayed
//       on; so is a countdown reaching AUTO_WAKE_TO_WIN_MS. The displays flash every AUTO_FLASH_EVERY_MS.
//       After a longer idle time it becomes OFF (not while a countdown runs).
// PEEK  woken from OFF (or a low battery's deep sleep) by a hold of OFF_PEEK_HOLD_MS: says how to turn it on ("LEt gO",
//       then "tAP" 3, 2, 1: s_ask), and dark again if that isn't done in time. Or by the page or USB: battery shown for
//       a few seconds, and PEEK_ON_PRESSES presses, or one held for POWER_ON_HOLD_MS, turn it on.
//       (The switches are light: a bump or a weight shifting mustn't light it.)
//       Otherwise back to where it was.
// OFF   switched off: PWR_EN low, light sleep, slow legacy BLE adverts so the page can still find it.
//       Battery checked hourly.
// Deep sleeps (everything unpowered, the game state in RTC RAM and flash): shipping (a choice), and
// the battery's: low (off with a low cell), dead and overdischarge. See batt_level_t.
typedef enum { PWR_ON, PWR_PEEK, PWR_OFF, PWR_AUTO } pwr_t;  // values are in the BLE state
static const char *const PWR_NAME[] = {"on", "peek", "off", "auto-off"};

#define OFF_PEEK_HOLD_MS   3000  // off: held this long (dark until then), it peeks
#define POWER_ON_HOLD_MS   3000  // a hold that starts during a peek turns it on
#define PEEK_ON_PRESSES    3     // ... or this many presses during the peek
// Turning it on by the lid, from off or low (shipping: SHIP_*), once held long enough: "LEt gO" till it's let go, then ASK_TAPS taps.
#define ASK_GO_MS       2000   // to let go in (held on past it: dark, until it's pressed anew)
#define ASK_GO_MIN_MS   800    // "LEt gO" shown at least this long: let go just as it lights, it would go by unseen
#define ASK_TAPS_MS     3000   // from letting go to the last tap
#define ASK_ALL_MS      4000   // from "LEt gO" to the last tap
#define ASK_TAPS        3
// In the peek a hold woke: when "LEt gO" came up, when it was let go (0: not yet), the taps so far. (Shipping's is
// ship_handshake, before the main loop.)
static struct {
    bool on, went;
    uint32_t from, go;
    int taps;
} s_ask;
static void ask_start(uint32_t now)
{
    memset(&s_ask, 0, sizeof s_ask);
    s_ask.on = true;
    s_ask.from = now;
}
static bool ask_late(uint32_t now)
{
    return now - s_ask.from >= (s_ask.went ? ASK_ALL_MS : ASK_GO_MS) || (s_ask.went && now - s_ask.go >= ASK_TAPS_MS);
}
// Presses during the current peek (the press that woke it doesn't count), and
// whether the current press started during the peek.
static int s_peek_presses;
static bool s_peek_hold;
static bool s_off_press;  // off: pressed, and the hold that could make it peek still counting
static bool s_face_closed;  // the lid's switches at the last pass: any closed
#define DIM_LEVEL            26                 // brightness cap while dimmed (10 %)
#define LOW_AUTO_OFF_MS      (11 * 60 * 1000)   // low battery: auto-off at most this long after the last event
#define AUTO_WAKE_TO_WIN_MS  (5 * 60 * 1000 + 5000)  // a countdown in auto-off turns it on here, for the last 5 min
#define AUTO_FLASH_EVERY_MS  20000              // auto-off: the displays show for a moment, for anyone looking
#define AUTO_FLASH_MS        1500  // won: the ring blinks on-off-on-off-on in it (AUTO_WON_BLINK_MS each)
#define AUTO_WON_BLINK_MS    300
#define OFF_BATT_CHECK_MS    (60 * 60 * 1000)
#define OFF_RECHECK_MS       60000              // off: a low reading is confirmed once before acting
#define DEAD_CHECK_MS        (60u * 60 * 1000)            // dead (deep sleep): watching for overdischarge
#define LOW_DEEP_CHECK_MS    (6u * 60 * 60 * 1000)    // low (deep sleep): the same, less often
#define DEAD_USB_CHECK_MS    (60u * 1000)            // dead on USB: a reading a minute (charging out, or not)
#define DEAD_FIRST_MS        (15u * 1000)            // just out of overdischarge: dead's first reading, the
                                                          // body diode charging meanwhile (PWR_EN still off)
// Overdischarge never turns PWR_EN on, so its only reading is VSYS with PWR_EN off: with USB that's the
// charger's output, a body diode (about 0.6-0.7 V) above the cell while it charges.
#define OVER_EXIT_MV         3900   // at least this: the cell is about 3.2 V or more: on to dead
#define OVER_SOON_MV         3700   // at least this: charging, not there yet: look again in OVER_SOON_MS
#define OVER_SOON_MS         (60u * 1000)
#define OVER_RETRY_MS        (15u * 60 * 1000)       // otherwise, or a USB that came and went: the only wake
// The overdischarge sleep with USB arms the timer and nothing else, not even USB: USB betrayal. VBUS can
// read digitally high from a supply too weak to charge the cell (through the body diode, with PWR_EN
// off), and if that could wake it, every wake would cost the cell a start's worth of energy and put
// nothing back. So with USB present it only looks again on the timer (OVER_SOON_MS while VSYS says it's
// charging, OVER_RETRY_MS otherwise), and a USB that came and went is ignored the same way.
// Into overdischarge: a reading under BATT_OVER_MV is the dead level (below BATT_DEAD_MV) like any other;
// overdischarge needs OVER_CONFIRM_N rest readings in a row under BATT_OVER_MV, each OVER_SPACING_MS at
// least after the last one counted, the last OVER_CONFIRM_MS at least after the first (over_note). Every
// rest reading counts (each dead wake takes one, whatever woke it), so on a shelf it takes about as many
// hourly dead wakes (on USB, a reading a minute: about 10 min); in use it can be quicker. A reading at or
// over BATT_OVER_MV clears the count; nothing else does (not a reset, not USB appearing). Overdischarge
// itself is unchanged by this (over_wake).
#define OVER_CONFIRM_N       10
#define OVER_SPACING_MS      (10u * 1000)
#define OVER_CONFIRM_MS      (10u * 60 * 1000)
#define OFF_BLE_MAX_MS       (8ULL * 24 * 3600 * 1000)    // off with BLE lasts this long at most
#define BATT_WARN_EVERY_MS   30000              // low battery while on: the battery shows briefly, with a beep
#define BATT_WARN_MS         900
#define BATT_WARN_QUIET_MS   10000              // ... but not within this long of any other sound (a capture,
                                                // the fanfare): it would read as part of it. It waits, and
                                                // goes only if the battery is still low by then.

// Battery levels, from the estimate below, on USB as on battery: a USB pin reading high isn't proof of
// charging (a weak supply can read high and charge nothing). Overdischarge is a state, not a reading: once
// in it, nothing turns PWR_EN on, so nothing reads the cell; only over_wake's rule leaves it.
//   normal          everything.
//   low      < 3.5  on works as usual, with warnings, and auto-off after 11 min idle at most. Off: no
//                   BLE (deep sleep); a press peeks and can turn it on.
//   dead     < 3.3  (0 %) out of regulation: no radio, speaker or LEDs. On (or auto-off) goes dark at
//                   once, keeping the game (clocks run on the LP timer) and checking the cell hourly. A
//                   press shows "bAtt Lo" at the lowest brightness and sleeps again. Only USB (or a new
//                   cell) brings it back: on USB it comes back in auto-off (or off).
//   overdischarge < 3.1  the cell is unprotected, so this is the only cut-out: deep sleep with only
//                   USB as a wake source, no timer. The clocks stop. Not a level a reading gives:
//                   a reading this low is dead, and only OVER_CONFIRM_N readings in a row, spread
//                   over OVER_CONFIRM_MS, go on into overdischarge (see over_note).
typedef enum { BATT_NORMAL, BATT_LOW, BATT_DEAD, BATT_OVER } batt_level_t;
static const char *const BATT_LEVEL_NAME[] = {"normal", "low", "dead", "overdischarge"};
#define BATT_LOW_MV        3500
#define BATT_DEAD_MV       3300
#define BATT_OVER_MV       3150  // (3.10 V until the entry needed a run of readings: OVER_CONFIRM_N)
#define BATT_HYST_MV       50    // a level is left upwards only this far above its threshold (see batt_level)
#define BATT_SAG_OVER_MV   3000  // the 1 min average of the loaded reading this low counts as overdischarge-near: dead
#define BATT_FALL_NV_PER_MS 500  // the OCV estimate falls at most 30 mV a minute (see batt_loaded)...
#define BATT_FAST_GAP_MV   150   // ...unless the 1 min loaded average is more than this far below it,
#define BATT_FAST_NV_PER_MS 1667 // then at up to 100 mV a minute, but only down to that distance above the average
#define BATT_TAU_MS        60000

static pwr_t s_pwr = PWR_ON;
static bool powered_on(void) { return s_pwr == PWR_ON; }
static bool s_periph_on;
static uint32_t s_last_activity;

// What the user last chose, saved in flash: any reset (USB, a crash, the cell swapped) comes back
// to it, and a peek goes back to it. Only a press, a hold or a page command changes it; nothing
// else turns the button on, and nothing but a press or command takes it out of shipping.
// (Auto-off isn't a choice: it's still "on". A dead battery doesn't change it either.)
typedef enum { INTENT_ON, INTENT_OFF, INTENT_SHIP } intent_t;
static const char *const INTENT_NAME[] = {"on", "off", "shipping"};
static intent_t s_intent;
static bool switched_on(void) { return s_intent == INTENT_ON; }

static void intent_set(intent_t i)
{
    if (i == s_intent) return;
    ESP_LOGI(TAG, "power choice: %s -> %s", INTENT_NAME[s_intent], INTENT_NAME[i]);
    s_intent = i;
    config_save_power((uint8_t)i);
}

// RTC RAM (kept through deep sleep and every reset but a power-on; check words catch that).
// When it was turned off, on the LP timer; and which deep sleep it's in.
typedef enum { DEEP_SHIP, DEEP_LOW, DEEP_DEAD, DEEP_OVER } deep_t;
static const char *const DEEP_NAME[] = {"shipping", "low battery", "dead battery", "overdischarge"};
static RTC_NOINIT_ATTR uint64_t s_off_since_rtc;
static RTC_NOINIT_ATTR uint32_t s_off_since_check;
static RTC_NOINIT_ATTR uint32_t s_deep_kind, s_deep_check;
// The run of readings under BATT_OVER_MV (see over_note): how many, the LP time of the first and of the
// last counted. Kept in NVS too ("over"), so a power-on (the cell's connection lost) doesn't restart it.
// s_over_prob: just out of overdischarge (over_wake), not yet a reading at or over BATT_OVER_MV: one
// reading under it goes straight back, as before the run existed.
static RTC_NOINIT_ATTR uint32_t s_over_n, s_over_first_ms, s_over_last_ms, s_over_prob, s_over_check;
// Shipping: turning it on takes a hold of SHIP_HOLD_MS, a prompt let-go, then ASK_TAPS taps (ship_wake,
// ship_handshake), asleep for nearly all of the hold. The step it's at, the lid switches that were closed when it went
// to sleep (their wake is on opening, not on closing: these also for the low battery's sleep), how often the lid
// bounced in this hold, and the LP time (ms) the step ends.
//   SHIP_WAIT   nothing going on: a press wakes it (or, still held from before, letting go; no light for that)
//   SHIP_HOLD   being held: letting go wakes it, or the end of the hold
//   SHIP_DEAF   let go too soon: only the timer wakes it, SHIP_HOLD_MS after that press, so tapping (a weight on it in
//               a moving car) costs a few short wakes every SHIP_HOLD_MS and never lights it
//   SHIP_NUMB   the same, for a lid that bounces while held down: afterwards it has to be let go first
typedef enum { SHIP_WAIT, SHIP_HOLD, SHIP_DEAF, SHIP_NUMB } ship_t;
#define SHIP_HOLD_MS    7000
#define SHIP_GO_MS      2000   // its ASK_*: a little tighter, as it's to stay off while it's carried
#define SHIP_TAPS_MS    2500
#define SHIP_ALL_MS     3000
#define SHIP_BOUNCES    3
static RTC_NOINIT_ATTR uint32_t s_lid_step, s_lid_closed, s_lid_bounces, s_lid_until, s_lid_check;
#define LID_CHECK 0x5A1DB0C5u
static uint32_t lid_seal(void) { return s_lid_step ^ s_lid_closed << 8 ^ s_lid_bounces << 16 ^ s_lid_until ^ LID_CHECK; }
#define OFF_SINCE_CHECK 0x0FF51ACEu
#define DEEP_CHECK 0xDEE95EEFu
#define OVER_CHECK 0x0BE2C0DEu
static void off_since_mark(void)
{
    s_off_since_rtc = esp_rtc_get_time_us();
    s_off_since_check = (uint32_t)s_off_since_rtc ^ OFF_SINCE_CHECK;
}
static bool long_off(void)
{
    if (s_off_since_check != ((uint32_t)s_off_since_rtc ^ OFF_SINCE_CHECK)) off_since_mark();
    return esp_rtc_get_time_us() - s_off_since_rtc > OFF_BLE_MAX_MS * 1000;
}
// Deep-sleep wakes since the last restart (they aren't restarts), and the last one's cause and time: to
// see what's waking it, on the page once it's back on. WAKE_*: what woke it.
enum { WAKE_OTHER, WAKE_TIMER, WAKE_LID, WAKE_USB, WAKE_EXT1_NONE };
static RTC_NOINIT_ATTR uint32_t s_wakes, s_wake_cause, s_wake_check;
static RTC_NOINIT_ATTR uint64_t s_wake_rtc_us;
#define WAKE_CHECK 0x3A4E5EEDu
static void wake_record(bool restart, int cause)
{
    if (restart || s_wake_check != (s_wakes ^ s_wake_cause ^ WAKE_CHECK)) s_wakes = s_wake_cause = 0;
    if (!restart) {
        s_wakes++;
        s_wake_cause = (uint32_t)cause;
        s_wake_rtc_us = esp_rtc_get_time_us();
    }
    s_wake_check = s_wakes ^ s_wake_cause ^ WAKE_CHECK;
}
// Every start (a reset of any kind, or a deep-sleep wake), in RTC RAM, for the page (the wake log
// characteristic): what started it, what it found, what it did. The last WAKE_LOG_N; only a power-on
// clears it, so a run of wakes or brown-outs that nobody could watch is still there once it's back on.
#define WAKE_LOG_N 15  // (20 until 2026-12-20, with 12-byte entries: 8 + 15 x 16 still fits the 256-byte value)
typedef struct {
    uint32_t ms;        // LP timer at the start (ms)
    uint8_t reset;      // esp_reset_reason()
    uint8_t cause;      // esp_sleep_get_wakeup_cause()
    uint8_t pins;       // the ext1 pins that woke it (bit n = IOn)
    uint8_t from;       // the deep sleep it was in (deep_t, 0xF = none) | the saved power choice << 4
    uint8_t went;       // WENT_*, | 0x80 once the radio started
    uint8_t mv10;       // the last rest reading: (mV - 2500) / 10, 0 = none
    uint16_t awake_ms;  // since the start (after the boot loader), at the last update
    uint32_t pc;        // after a panic or a watchdog: where it was (see s_panic_pc); 0 otherwise (from 2026-12-20)
} wake_log_t;
_Static_assert(sizeof(wake_log_t) == 16, "wake_log_t: the page and diag_read read 16-byte entries");
// The last panic's PC, kept in RTC RAM for the start after it: IDF's panic handler is wrapped (-Wl,--wrap in
// src/CMakeLists.txt). abort() and a failed assert both go through panic_abort: for abort() the PC it reports (its
// caller's, in the details text), else the exception's own address. A watchdog's panic goes through it too.
#define PANIC_MARK 0x50634d6bu
static RTC_NOINIT_ATTR uint32_t s_panic_pc, s_panic_mark;
extern bool g_panic_abort;
extern char *g_panic_abort_details;
void __real_esp_panic_handler(panic_info_t *info);
void IRAM_ATTR __wrap_esp_panic_handler(panic_info_t *info)
{
    uint32_t pc = (uint32_t)info->addr;
    const char *d = g_panic_abort ? g_panic_abort_details : NULL;
    for (; d && *d; d++)  // "abort() was called at PC 0x4201756f on core 0"
        if (d[0] == 'P' && d[1] == 'C' && d[2] == ' ' && d[3] == '0' && d[4] == 'x') {
            uint32_t v = 0;
            int k = 5;
            for (;; k++) {
                char c = d[k];
                int h = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
                if (h < 0) break;
                v = v << 4 | (uint32_t)h;
            }
            if (k > 5) pc = v;
            break;
        }
    s_panic_pc = pc;
    s_panic_mark = PANIC_MARK;
    __real_esp_panic_handler(info);
}
enum { WENT_RUNNING = 0, WENT_DEEP = 1, WENT_BACK = 5, WENT_PEEK = 9, WENT_ON, WENT_OFF, WENT_AUTO };  // DEEP, BACK: + deep_t
static RTC_NOINIT_ATTR wake_log_t s_wlog[WAKE_LOG_N];
static RTC_NOINIT_ATTR uint32_t s_wlog_head, s_wlog_count, s_wlog_check;
#define WLOG_CHECK 0x7A6E1060u
static wake_log_t *s_wlog_cur;
static void wake_log_start(uint8_t reset, uint8_t cause, uint8_t pins, uint8_t from)
{
    if (reset == ESP_RST_POWERON || s_wlog_check != (s_wlog_head ^ s_wlog_count ^ WLOG_CHECK) ||
        s_wlog_head >= WAKE_LOG_N || s_wlog_count > WAKE_LOG_N)
        s_wlog_head = s_wlog_count = 0;
    s_wlog_cur = &s_wlog[s_wlog_head];
    bool crash = reset == ESP_RST_PANIC || reset == ESP_RST_INT_WDT || reset == ESP_RST_TASK_WDT || reset == ESP_RST_WDT ||
                 reset == ESP_RST_CPU_LOCKUP;
    uint32_t pc = crash && s_panic_mark == PANIC_MARK ? s_panic_pc : 0;
    s_panic_mark = 0;
    *s_wlog_cur = (wake_log_t){.ms = (uint32_t)(esp_rtc_get_time_us() / 1000), .reset = reset, .cause = cause, .pins = pins, .from = from, .pc = pc};
    s_wlog_head = (s_wlog_head + 1) % WAKE_LOG_N;
    if (s_wlog_count < WAKE_LOG_N) s_wlog_count++;
    s_wlog_check = s_wlog_head ^ s_wlog_count ^ WLOG_CHECK;
}
static void wake_log_went(int went)
{
    if (!s_wlog_cur) return;
    s_wlog_cur->went = (uint8_t)((s_wlog_cur->went & 0x80) | went);
    int64_t ms = esp_timer_get_time() / 1000;
    s_wlog_cur->awake_ms = ms > 65535 ? 65535 : (uint16_t)ms;
}
static void wake_log_clear(void)
{
    s_wlog_head = s_wlog_count = 0;
    s_wlog_check = WLOG_CHECK;
    s_wlog_cur = NULL;
}
static void wake_log_batt(int mv)
{
    if (s_wlog_cur && mv > 2500) s_wlog_cur->mv10 = mv >= 5050 ? 255 : (uint8_t)((mv - 2500) / 10);
}
// The characteristic's value: version 1, count, entry size, 0, the LP timer now (u32 ms), then the
// entries, oldest first. (Read on the host task; an entry being updated meanwhile is at worst a moment old.)
static size_t wake_log_read(uint8_t *buf, size_t max)
{
    if (max < 8) return 0;
    uint32_t n = s_wlog_count <= WAKE_LOG_N ? s_wlog_count : 0, now = (uint32_t)(esp_rtc_get_time_us() / 1000);
    if (8 + n * sizeof(wake_log_t) > max) n = (max - 8) / sizeof(wake_log_t);
    buf[0] = 1;
    buf[1] = (uint8_t)n;
    buf[2] = sizeof(wake_log_t);
    buf[3] = 0;
    memcpy(buf + 4, &now, 4);
    for (uint32_t i = 0; i < n; i++)
        memcpy(buf + 8 + i * sizeof(wake_log_t), &s_wlog[(s_wlog_head + WAKE_LOG_N - n + i) % WAKE_LOG_N], sizeof(wake_log_t));
    return 8 + n * sizeof(wake_log_t);
}
static int deep_kind_saved(void) { return s_deep_check == (s_deep_kind ^ DEEP_CHECK) && s_deep_kind <= DEEP_OVER ? (int)s_deep_kind : -1; }
static uint32_t over_seal(void) { return s_over_n ^ s_over_first_ms ^ s_over_last_ms ^ (s_over_prob << 31) ^ OVER_CHECK; }
static bool over_valid(void) { return s_over_check == over_seal(); }
static void over_set(uint32_t n, uint32_t first, uint32_t last)
{
    s_over_n = n;
    s_over_first_ms = first;
    s_over_last_ms = last;
    s_over_check = over_seal();
}
static void over_prob_set(bool on)
{
    s_over_prob = on;
    s_over_check = over_seal();
}
typedef struct {
    uint32_t n, span_ms;  // readings in the run, and from its first to its last
    uint32_t prob;        // s_over_prob
} over_nv_t;
static void over_save(void)
{
    over_nv_t v = {s_over_n, s_over_last_ms - s_over_first_ms, s_over_prob};
    config_blob_save("over", &v, sizeof v);
}
// At the start: the RTC copy, or after a power-on (or a bad check word) the NVS copy, its times moved to
// end just now (the next reading counts from OVER_SPACING_MS after the start).
static void over_restore(void)
{
    if (s_reset_reason != ESP_RST_POWERON && over_valid()) return;
    over_nv_t v;
    uint32_t now = (uint32_t)(esp_rtc_get_time_us() / 1000);
    s_over_prob = 0;
    if (config_blob_load("over", &v, sizeof v) && v.n < 100000 && v.span_ms < 0x80000000u) {
        s_over_prob = v.prob == 1;
        over_set(v.n, v.n ? now - v.span_ms : 0, v.n ? now : 0);
    } else {
        over_set(0, 0, 0);
    }
}
// Every rest reading: a reading under BATT_OVER_MV adds to the run (if OVER_SPACING_MS after the last
// one counted), one at or over it ends it.
static void over_note(int mv)
{
    uint32_t now = (uint32_t)(esp_rtc_get_time_us() / 1000);
    if (mv >= BATT_OVER_MV) {
        if (s_over_prob) {
            over_prob_set(false);
            over_save();
        }
        if (s_over_n) {
            ESP_LOGI(TAG, "%d mV: the run of %lu readings under overdischarge ended", mv, (unsigned long)s_over_n);
            diag_ev(DEV_OVER, 0, (uint16_t)mv);
            over_set(0, 0, 0);
            over_save();
        }
        return;
    }
    if (s_over_prob) {  // just out of overdischarge: back at once (over_wake), its run counted as done
        over_set(OVER_CONFIRM_N, now - OVER_CONFIRM_MS, now);
        over_save();
        ESP_LOGW(TAG, "%d mV: first reading since overdischarge still under it: back", mv);
        diag_ev(DEV_OVER, 0xFF, (uint16_t)mv);
        return;
    }
    if (s_over_n && now - s_over_last_ms < OVER_SPACING_MS) return;  // too soon after the last to count
    if (!s_over_n) over_set(1, now, now);
    else over_set(s_over_n + 1, s_over_first_ms, now);
    over_save();
    ESP_LOGW(TAG, "%d mV: under overdischarge %lu time(s) in a row, over %lu s", mv, (unsigned long)s_over_n,
             (unsigned long)((now - s_over_first_ms) / 1000));
    diag_ev(DEV_OVER, (uint8_t)(s_over_n > 255 ? 255 : s_over_n), (uint16_t)mv);
}
static bool over_confirmed(void) { return s_over_n >= OVER_CONFIRM_N && s_over_last_ms - s_over_first_ms >= OVER_CONFIRM_MS; }

static uint32_t s_next_batt_check, s_next_batt_warn, s_next_flash, s_flash_until;
static int s_low_readings;
static uint32_t s_last_sound;  // while on: the last loop pass with a sound playing
static bool s_dim, s_sparse;
static esp_pm_lock_handle_t s_usb_lock;
static bool s_usb_lock_held;
static bool s_usb_pll_held;  // the BBPLL kept on for the USB block (a host, or USB_FORCE): not for stay-awake alone
static bool s_usb_seen;  // USB power at the last usb_lock_update (logged on a change)
// What USB does to light sleep (until a restart): USB_KEEP awake for a host (usb_lock_update; the usual), USB_IGNORE (serial "u0", op 26
// sub 1 mode 2: light sleep as on a battery, off the bus), USB_FORCE (op 26 sub 1 mode 1: awake even without USB).
enum { USB_KEEP = 0, USB_FORCE = 1, USB_IGNORE = 2 };
static uint8_t s_usb_mode;

static void startup_test(void);
static uint16_t awake_permille(void);
static void game_save(void);
static void game_save_as(pwr_t pwr);
static void game_save_flash(void);
static void game_flash_clear(void);
static uint8_t s_last_frame_valid;

// The chip's own temperature sensor (the die, not the air: it runs warmer than the board around it), read every
// TEMP_EVERY_MS. TEMP_NONE: no reading.
#define TEMP_EVERY_MS 10000
#define TEMP_NONE INT8_MIN
static int8_t s_temp_c = TEMP_NONE;
static void temp_tick(uint32_t now)
{
    static temperature_sensor_handle_t h;
    static bool failed;
    static uint32_t next;
    if (failed || (int32_t)(now - next) < 0) return;
    next = now + TEMP_EVERY_MS;
    if (!h) {
        temperature_sensor_config_t c = TEMPERATURE_SENSOR_CONFIG_DEFAULT(-10, 80);
        if (temperature_sensor_install(&c, &h) != ESP_OK) {
            failed = true;
            ESP_LOGW(TAG, "temperature sensor: install failed");
            return;
        }
    }
    float t;
    // Enabled only for the reading (it holds a clock while enabled).
    if (temperature_sensor_enable(h) == ESP_OK) {
        s_temp_c = temperature_sensor_get_celsius(h, &t) == ESP_OK ? (int8_t)(t < -127 ? -127 : t > 127 ? 127 : t + (t < 0 ? -0.5f : 0.5f)) : TEMP_NONE;
        temperature_sensor_disable(h);
    }
}

static bool s_usb;  // USB power, from the VBUS pin's digital level (updated every loop pass)
static bool on_usb(void) { return s_usb; }

// Radio-start faults. The guard (diag.c) catches a radio start that hasn't finished in 6 s (libphy polling
// an RF ready bit that never sets: ram_set_chan_freq_sw_start, 0x600A00CC bit 8) and aborts: a panic, a
// core dump, a reset. That reset alone didn't clear it: units went round hang, abort, reset, hang for
// hours. So faults close together escalate. s_rec_n counts faults each within REC_WINDOW_MS of the one
// before (a fault later than that starts the count at 1 again; a radio that starts doesn't reset it, so a
// fault, start, fault, start run still escalates). In RTC RAM with a check word; a power-on clears it.
//   every fault  the start after the panic first deep-sleeps REC_SLEEP_MS with nothing armed but the timer
//                (the PMU powers the HP and modem domains down), then carries on as after the fault
//   1st          then as usual: the radio starts RADIO_START_DELAY_MS after the start-up
//   2nd          an on-style start: peripherals, displays and LEDs lit (no sound), the radio started with
//                them on, then back to the mode it was in
//   3rd          blocked (s_rec_blocked, kept until a press turns it on): no radio, and off becomes the low
//                battery's deep sleep (a press peeks as from there; batt_deep)
// With the battery low or worse, a fault in the current run leaves the radio off for that start.
#define REC_SLEEP_MS         1000
#define REC_WINDOW_MS        (10u * 60 * 1000)
#define RADIO_START_DELAY_MS 500
static RTC_NOINIT_ATTR uint32_t s_rec_n, s_rec_slept, s_rec_last_ms, s_rec_blocked, s_rec_check;  // slept: 0 not yet, 1 in it, 2 done
#define REC_CHECK 0x5EC0FE12u
static bool s_radio_block;           // the radio is not to start (see above)
static uint32_t s_radio_not_before;  // local ms: the radio's earliest start this boot
static uint32_t rec_seal(void) { return s_rec_n ^ (s_rec_slept << 16) ^ s_rec_last_ms ^ (s_rec_blocked << 24) ^ REC_CHECK; }
static bool rec_valid(void) { return s_rec_check == rec_seal(); }
static void rec_reset(void)
{
    s_rec_n = s_rec_slept = s_rec_last_ms = s_rec_blocked = 0;
    s_rec_check = rec_seal();
}
static void rec_slept_set(uint32_t slept)
{
    s_rec_slept = slept;
    s_rec_check = rec_seal();
}
static uint32_t lp_now_ms(void) { return (uint32_t)(esp_rtc_get_time_us() / 1000); }
// Faults in the current run: 0 once REC_WINDOW_MS has passed since the last.
static uint32_t rec_n(void) { return rec_valid() && lp_now_ms() - s_rec_last_ms < REC_WINDOW_MS ? s_rec_n : 0; }
// From the guard, just before its abort (esp_timer task).
static void rec_on_hang(void)
{
    s_rec_n = rec_n() + 1;
    s_rec_last_ms = lp_now_ms();
    s_rec_slept = 0;
    if (s_rec_n >= 3) s_rec_blocked = 1;
    s_rec_check = rec_seal();
}
static bool rec_blocked(void) { return rec_valid() && s_rec_blocked; }
// Turned on by a press: try the radio again.
static void rec_user_on(void)
{
    if (!s_radio_block && !rec_blocked() && !rec_n()) return;
    ESP_LOGW(TAG, "turned on: radio allowed again (faults in a row %lu)", (unsigned long)rec_n());
    diag_ev(DEV_REC, DIAG_REC_USER_ON, (uint16_t)rec_n());
    s_radio_block = false;
    rec_reset();
}

// The battery estimate: an estimate of the cell's open-circuit voltage, held as a peak of the readings.
// (While charging the terminal sits above the OCV, so then it reads high; discharging, it's the nearest
// thing to the OCV there is.) A rest reading (nothing powered) is taken as it is. A loaded reading above
// the estimate pushes it up at once: the moment the load lets go (between a sound's notes, say) is the
// one nearest the OCV. Below, it pulls it down by at most 30 mV a minute: within that of the highest
// reading of the last minute or so, which a moment with the LEDs, speaker and radio all quiet keeps near
// the OCV, while a real fall (a dying or cooling cell) shows within minutes. A small cell can fall faster
// still (a 200 mAh cell at 200 mA: 100 mV a minute or more at the knee below 3.6 V), so when the one-minute loaded average
// is more than BATT_FAST_GAP_MV below the estimate it falls at up to 100 mV a minute, but never to less
// than BATT_FAST_GAP_MV above the average. The average sits below the OCV by the load's droop, so as long
// as that droop (a loud sound included) is under BATT_FAST_GAP_MV, the fast fall can't take the estimate
// below the OCV: a fanfare can start it, but it stops at the OCV, and the next recovered reading holds it.
// The average also backs it up near the bottom (below BATT_SAG_OVER_MV counts as dead), and the
// brown-out detector watches the loaded 3.3 V rail.
// VSYS is the cell's terminal whenever QBAT1 is on (PWR_EN high), on USB too: then it's the cell charging,
// a little above its open-circuit voltage, and counts like any loaded reading. (Only with QBAT1 off and USB
// present is VSYS the charger's output, and nothing reads it then: a rest reading turns PWR_EN on first.)
// USB appearing or going starts the estimate again, from the next reading.
static int64_t s_batt_nv;  // the OCV estimate in nV (0 = none yet; 30 mV a minute is 500 nV a ms)
static int s_batt_mv;  // the same in mV
static int s_batt_avg_uv;  // 1 min average of the loaded readings, in uV (it moves a few uV a loop pass)
static int s_batt_avg_mv;  // the same in mV (0 = none)
static uint32_t s_batt_at;
// A failed read (SENSE_ERR) is no reading. (It used to come through as -2 mV, which counted as
// overdischarge, and in off that went straight to a deep sleep only USB could wake.) A low reading is
// read again by sense.c after rebuilding the ADC, and then believed.
static void batt_rest(int mv, uint32_t now)
{
    if (mv < 0) {
        if (BOARD_HAS_VSYS_SENSE) ESP_LOGW(TAG, "battery rest reading failed: ignored");
        return;
    }
    wake_log_batt(mv);
    diag_ev(DEV_BATT, 0, (uint16_t)mv);
    over_note(mv);
    s_batt_nv = mv * 1000000LL;
    s_batt_mv = mv;
    s_batt_avg_uv = s_batt_avg_mv = 0;
    s_batt_at = now;
}
static void batt_loaded(int mv, uint32_t now)
{
    if (mv < 0) return;  // a failed read (see batt_rest)
    uint32_t dt = now - s_batt_at;
    s_batt_at = now;
    s_batt_avg_uv = s_batt_avg_uv ? s_batt_avg_uv + (int)(((int64_t)(mv * 1000 - s_batt_avg_uv) * (int64_t)(dt > BATT_TAU_MS ? BATT_TAU_MS : dt)) / BATT_TAU_MS) : mv * 1000;
    s_batt_avg_mv = s_batt_avg_uv / 1000;
    int64_t nv = mv * 1000000LL;
    if (!s_batt_nv || nv >= s_batt_nv) {
        s_batt_nv = nv;
    } else {
        int64_t t = dt > 60000 ? 60000 : dt;
        int64_t fall = t * BATT_FALL_NV_PER_MS;
        int64_t floor_nv = ((int64_t)s_batt_avg_uv + BATT_FAST_GAP_MV * 1000) * 1000;  // the fast fall's floor
        if (s_batt_avg_uv && s_batt_nv > floor_nv) {
            int64_t fast = t * BATT_FAST_NV_PER_MS;
            if (fast > s_batt_nv - floor_nv) fast = s_batt_nv - floor_nv;
            if (fast > fall) fall = fast;
        }
        int64_t gap = s_batt_nv - nv;
        s_batt_nv -= fall < gap ? fall : gap;
    }
    s_batt_mv = (int)(s_batt_nv / 1000000);
}
static void batt_forget(void) { s_batt_nv = 0; s_batt_mv = s_batt_avg_uv = s_batt_avg_mv = 0; }
static batt_level_t level_at(int mv, int avg)
{
    if (mv < BATT_DEAD_MV || (avg && avg < BATT_SAG_OVER_MV)) return BATT_DEAD;
    if (mv < BATT_LOW_MV) return BATT_LOW;
    return BATT_NORMAL;
}
// With hysteresis: getting worse is at once, getting better needs BATT_HYST_MV over the threshold. The
// estimate jumps up on any loaded reading above it and falls back (at 3 V a minute, as it was by mistake), so a cell sitting
// at a threshold crossed it both ways every minute or two (the page's "low" came and went). With no
// reading yet (after a start, or USB appearing or going) it stays where it was.
static batt_level_t s_cell_lvl;  // the cell's level, on USB too (charge_hold)
static batt_level_t batt_level(void)
{
    if (s_batt_mv) {
        batt_level_t l = level_at(s_batt_mv, s_batt_avg_mv);
        if (l < s_cell_lvl) {
            batt_level_t up = level_at(s_batt_mv - BATT_HYST_MV, s_batt_avg_mv ? s_batt_avg_mv - BATT_HYST_MV : 0);
            l = up < s_cell_lvl ? up : s_cell_lvl;
        }
        s_cell_lvl = l;
    }
    return s_cell_lvl;
}
// For the battery % and the page: the estimate (the latest reading until there is one).
static int batt_now_mv(void) { return s_batt_mv ? s_batt_mv : s_vsys_mv; }

static void activity(uint32_t now) { s_last_activity = now; }
static uint32_t idle_ms(uint32_t now)
{
    // (Activity stamped a moment after this loop's "now" must count as no idle time, not as 49 days of it.)
    int32_t since = (int32_t)(now - s_last_activity);
    return since > 0 ? (uint32_t)since : 0;
}
// A countdown running on this button (it decides the game, so it keeps the button in it).
static bool countdown_running(void)
{
    return s_running && s_owner >= 0 && s_winner < 0 && has_clock(s_owner) && !s_cfg.count_up;
}

// USB keeps the chip out of light sleep, with the 48 MHz USB clock (the BBPLL) running, while it's on, peeking or
// auto-off (switched off it never does: it may be charging from a power bank): for USB_PLUG_MS after USB power appears
// (or a start, or turning on, with it there), so a host can enumerate, and then for as long as a host sends frames (SOF,
// every 1 ms to a configured device), until USB_FRAMES_MS after the last one seen. USB power alone (a charger, a power
// bank) then lets it light-sleep. When it isn't held awake it's off the bus (usb_bus), as with the cable out: IDF turns the USB pad off
// for each light sleep and on at each wake, so a PC saw a device come and go many times a second and never answer, and
// marked the port as failed until a replug (an off button plugged in, 2026-12-29). It goes on the bus only once held
// awake, and off it before sleep is allowed. That holds nothing awake by itself. With "Stay awake while on" set it's on
// the bus for as long as that keeps it awake with USB power there. None of it keeps it out of a deep sleep: a dead cell
// goes to sleep with a PC talking to it (batt_deep), as USB power being there doesn't mean it's enough.
// A PC that slept finds it gone; turning it on from off, or a replug, brings it back.
// IDF's own lock
// (CONFIG_USJ_NO_AUTO_LS_ON_CONNECTION, off) wasn't enough: its tick hook decides the host has gone when a tick finds no USB frame (SOF) since the tick before,
// and after the tick interrupt has been held off 4 ms or more, the catch-up ticks run back to back, find none,
// and it lets go of both its lock and the BBPLL. The CPU's next drop to 40 MHz then turns the BBPLL off, the USB
// block stops, it never sees another frame, and the port is dead until a replug (2026-12-10: ports died seconds
// to minutes after plugging in or opening them, every button). The same hook still adds and drops IDF's BBPLL
// consumer without the option, so ours is still needed. The BBPLL count is IDF's (esp_private/rtc_clk.h);
// its tick hook changes it from an interrupt, so ours is changed with interrupts off.
// "Stay awake while on" (the setting: CONFIG_SLEEP_ON clear; the default until 2026-12-18): the same lock on a battery too (on,
// peeking, auto-off), so no light sleep with the radio running (the CPU clock as power management sets it). A workaround, not a fix:
// 2026-12-10 light sleep with BLE running hung a button for good twice on this branch (12 min in on ESP-IDF 5.5.1,
// about 7 s in on 5.5.6, caught by the LP watchdog); main never needed it, and what in this branch makes it needed
// isn't known yet. Once it is, it belongs to that condition only. The cost is battery current while on (not
// measured). A crash with light sleep allowed while on puts the setting back to awake (stay_awake_after_crash).
// Serial "u0" only stops USB power keeping it awake (for testing light sleep on USB, with the setting off).
#define SLEEP_ON_MARK 0x736c706fu  // s_sleep_on_mark: light sleep was allowed while on, peeking or auto-off
static RTC_NOINIT_ATTR uint32_t s_sleep_on_mark;
#define USB_PLUG_MS 30000
#define USB_FRAMES_MS 3000
static uint32_t s_usb_until;  // local ms: awake for a host until then
static uint16_t s_usb_sof;    // the USB block's frame number when last looked at
static bool s_usb_was_off = true;
static int8_t s_usb_on_bus = -1;  // usb_bus, as last set (-1: not since the start; it's on it from reset)
static void usb_lock_update(uint32_t now)
{
    if (!s_usb_lock || s_reboot_at) return;  // (a restart on its way: as usb_replug has it)
    bool usb = on_usb();
    if (usb != s_usb_seen) diag_ev(DEV_USB, usb, (uint16_t)s_vbus_mv);
    if (usb && (!s_usb_seen || (s_usb_was_off && s_pwr != PWR_OFF))) {
        s_usb_until = now + USB_PLUG_MS;
        ESP_LOGI(TAG, "USB: awake %d s for a host to connect", USB_PLUG_MS / 1000);
    }
    s_usb_seen = usb;
    s_usb_was_off = s_pwr == PWR_OFF;
    if (usb && s_usb_pll_held) {  // (the frame number only moves with the USB clock running)
        uint16_t f = (uint16_t)USB_SERIAL_JTAG.fram_num.sof_frame_index;
        if (f != s_usb_sof && (int32_t)(s_usb_until - (now + USB_FRAMES_MS)) < 0) s_usb_until = now + USB_FRAMES_MS;
        s_usb_sof = f;
    }
    bool host = usb && (int32_t)(s_usb_until - now) > 0;
    bool stay = !(s_cfg.scan_flags & CONFIG_SLEEP_ON);
    // USB keeps the chip awake and the BBPLL on (the USB block's 48 MHz comes from it, and the CPU's drop to the
    // 40 MHz crystal would otherwise turn it off). Stay-awake keeps it out of light sleep; the BBPLL (and the bus) only
    // with USB power there, otherwise the CPU clock is left to power management as usual.
    bool usb_want = (((host || (stay && usb)) && s_usb_mode != USB_IGNORE) || s_usb_mode == USB_FORCE) && s_pwr != PWR_OFF;
    bool want = (usb_want || stay) && s_pwr != PWR_OFF;
    s_sleep_on_mark = !want && s_pwr != PWR_OFF ? SLEEP_ON_MARK : 0;
    if (want == s_usb_lock_held && usb_want == s_usb_pll_held && s_usb_on_bus == usb_want) return;
    if (want != s_usb_lock_held) {
        diag_ev(DEV_USB, want ? 3 : 4, (uint16_t)s_vbus_mv);
        ESP_LOGI(TAG, "USB: %s", want ? (usb_want ? "staying awake (a USB host)" : "staying awake (on)") : "light sleep allowed again");
    }
    if (want && !s_usb_lock_held) esp_pm_lock_acquire(s_usb_lock);
    if (!usb_want && s_usb_on_bus != 0) {  // (before its clock can stop)
        ESP_LOGI(TAG, "USB: off the bus");  // (the last a PC sees of it)
        usb_bus(false);
    }
    if (usb_want != s_usb_pll_held) {
        portDISABLE_INTERRUPTS();
        if (usb_want) rtc_clk_bbpll_add_consumer();
        else rtc_clk_bbpll_remove_consumer();
        portENABLE_INTERRUPTS();
    }
    if (usb_want && s_usb_on_bus != 1) usb_bus(true);
    s_usb_on_bus = usb_want;
    if (!want && s_usb_lock_held) esp_pm_lock_release(s_usb_lock);
    s_usb_lock_held = want;
    s_usb_pll_held = usb_want;
}

// PWR_EN also closes QBAT1, the charger's (TP4057 on VSYS) only full path into the cell: with it open the
// cell charges only through QBAT1's body diode, to a diode drop under the charger. So with USB's digital
// level high it's held on, in every state and through deep sleep, except in overdischarge (never PWR_EN
// there: the diode charges the cell regardless).
static bool s_dead_first;  // this start came out of overdischarge: the first dead sleep keeps PWR_EN off
static bool charge_hold(void) { batt_level(); return on_usb() && s_cell_lvl != BATT_OVER && !s_dead_first; }
static bool s_pwr_en_level;
// PWR_EN drives AO3400 gate (100k pull-down), which pulls the AO3401 gates (100k pull-ups) of VSYS and
// 3V3_SW. 3V3_SW's 10.2 uF, discharged while off, shares charge with the MCU rail's ~25 uF when it closes:
// on its own that's about 3.3 V x 25 / 35 = 2.3 V, under the brown-out detector's 2.51 V, unless the LDO
// fills it as fast. So a rise goes through the pad's pull-up first (about 45k against the 100k pull-down:
// about 2.3 V on the AO3400 gate, a time constant of some tens of us), crossing the threshold slowly, and
// only then the drive (weakest, see power_pins_init), then a wait before returning so nothing the caller
// does next runs while the rails settle. The fall is driven at once. A radio that isn't running yet may not
// start until PWR_EN_RADIO_MS after a rise (s_radio_not_before).
#define PWR_EN_SOFT_US  300
#define PWR_EN_AFTER_US 300
#define PWR_EN_RADIO_MS 50
static bool s_pwr_en_out;  // the level PWR_EN is driven to now (power_pins_init: low)
static uint32_t now_ms(void);
// Every write to PWR_EN after power_pins_init goes through here (and the deep-sleep hold freezes what this
// left). A write of the level it's at already does nothing.
static void pwr_en_write(bool on)
{
    if (on == s_pwr_en_out) return;
#if BOARD_HAS_PWR_EN
    if (on) {
        gpio_set_direction(PIN_PWR_EN, GPIO_MODE_INPUT);  // released first: the 100k still holds it low
        gpio_pullup_en(PIN_PWR_EN);                       // the slow rise
        gpio_set_level(PIN_PWR_EN, 1);                    // (output register only, while it's an input)
        esp_rom_delay_us(PWR_EN_SOFT_US);
        gpio_set_direction(PIN_PWR_EN, GPIO_MODE_OUTPUT);  // then the (weakest) drive
        gpio_pullup_dis(PIN_PWR_EN);
        esp_rom_delay_us(PWR_EN_AFTER_US);
        if (!s_radio) {
            uint32_t t = now_ms() + PWR_EN_RADIO_MS;
            if ((int32_t)(t - s_radio_not_before) > 0) s_radio_not_before = t;
        }
    } else {
        gpio_set_level(PIN_PWR_EN, 0);
    }
#endif
    s_pwr_en_out = on;
}
// The setting (CONFIG_PWR_HOLD): PWR_EN kept on while on or auto-off, as charge_hold does on USB, so the only
// PWR_EN rises are at turning on and in the off modes, not at each auto-off display flash (2026-12-19/20: 059A's
// brown-outs, nearly all within about 2 s of a flash, on battery only). Not with the radio off or a dead battery.
// Costs whatever VSYS and 3V3_SW draw idle (the displays and LEDs dark).
static bool pwr_hold(void)
{
    return (s_cfg.scan_flags & CONFIG_PWR_HOLD) && (s_pwr == PWR_ON || s_pwr == PWR_AUTO) && s_radio && batt_level() < BATT_DEAD;
}
static void pwr_en_apply(void)
{
    bool on = s_periph_on || charge_hold() || pwr_hold();
    pwr_en_write(on);
    if (on != s_pwr_en_level) diag_ev(DEV_PWREN, on, 0);
    s_pwr_en_level = on;
}

static void periph_power(bool on)
{
    if (on == s_periph_on) return;
    if (on) {
        pwr_en_write(true);
        vTaskDelay(pdMS_TO_TICKS(30));  // rails settle; GN1650 power-up
        display_init();
        s_last_frame_valid = 0;
        s_periph_on = true;
        audio_set_allowed(batt_level() < BATT_DEAD);
    } else {
        audio_set_allowed(false);
        uint8_t blank[4] = {0};
        display_set(0, blank, 0);
        display_set(1, blank, 0);
        rgb_t frame[LED_COUNT] = {0};
        leds_show(frame, LED_COUNT);  // matters on USB, where VSYS stays up
        vTaskDelay(pdMS_TO_TICKS(5));
        s_periph_on = false;
        pwr_en_apply();  // (stays on while charging)
    }
}

// Unloaded battery reading while dark: power VSYS just long enough to read it.
// Averaged over REST_SAMPLES conversions (a few ms): the start that comes before it costs far more,
// and the overdischarge run counts these (over_note).
#define REST_SAMPLES 256
static int read_batt_rest(void)
{
#if !BOARD_HAS_VSYS_SENSE
    return SENSE_ERR;  // (no battery sensing: never a reading)
#endif
    if (s_periph_on) return sense_vsys_mv();
    pwr_en_write(true);
    vTaskDelay(pdMS_TO_TICKS(50));  // divider filter is ~5 ms; the LED caps charge too
    int mv = sense_vsys_mv_n(REST_SAMPLES);  // (PWR_EN on: VSYS is the cell)
    pwr_en_apply();
    return mv;
}
static void batt_check_rest(uint32_t now)
{
    batt_rest(read_batt_rest(), now);
}

// Deep sleep (~10 uA) with everything unpowered. The game state goes to RTC RAM (kept, with the LP
// timer for the time) and to flash (for a power-on). Wakes:
//   shipping, low  USB appearing or going, a lid press, or letting go of one still held (and for low, a timer:
//                  overdischarge watch; shipping has one only during a hold's steps, see ship_t)
//   dead           the same, the timer hourly; a press only shows "bAtt Lo"
//   overdischarge  USB appearing only: no timer, no press (the pull-ups are off too)
// BOOT (IO9) isn't an LP pin, so it can't wake deep sleep.
static void sleep_now(deep_t kind, bool back);
static void lp_wdt_set(bool on);
static void deep_sleep(deep_t kind)
{
    if (kind == DEEP_DEAD && over_confirmed()) kind = DEEP_OVER;  // (see OVER_CONFIRM_N)
    if (kind == DEEP_OVER) s_running = false;  // nothing keeps time any more
    game_save();
    game_save_flash();
    sleep_now(kind, false);
}
// The same without saving the game: for a wake that goes straight back, before the game is restored
// (the saved copy, and its LP-timer time, are still right).
static ship_t s_ship_next;  // the step the next shipping sleep is in (see ship_t), with its end and bounces so far
static uint32_t s_ship_until, s_ship_bounces;
static uint32_t s_over_timer_ms;  // the next overdischarge sleep's only wake (0: by rule, see sleep_now)
static void sleep_now(deep_t kind, bool back)
{
    if (kind == DEEP_DEAD && over_confirmed()) kind = DEEP_OVER;  // (see OVER_CONFIRM_N)
    if (kind == DEEP_OVER && (s_over_n || s_over_prob)) {  // in: the run that brought it here is done with
        s_over_prob = 0;
        over_set(0, 0, 0);
        over_save();
    }
    if (kind == DEEP_OVER) s_cell_lvl = BATT_OVER;  // (before anything below looks at charge_hold)
    update_keep();  // (a deep-sleep wake is a reset to the bootloader: it would end a new image's trial)
    diag_ev(DEV_DEEP, (uint8_t)kind, back);
    s_deep_kind = kind;
    s_deep_check = kind ^ DEEP_CHECK;
    bool press_wake = kind != DEEP_OVER;
    ESP_LOGW(TAG, "deep sleep: %s (battery %d mV%s)", DEEP_NAME[kind], s_batt_mv, on_usb() ? ", USB" : "");
    wake_log_went((back ? WENT_BACK : WENT_DEEP) + kind);
    if (s_radio) slog_flush(), ftm_stop(), ble_stop();  // (slog_flush writes nothing once the battery is dead)  // IDF: Wi-Fi, BLE host and controller down before sleeping
    periph_power(false);
    // A switch that's closed wakes on opening instead, so a held lid can't wake it over and over: it takes a release
    // before the next press. (Low and dead wait up to 5 s for it first.)
    bool ship = kind == DEEP_SHIP;
    for (int i = 0; i < 500 && press_wake && !ship && any_face_raw(); i++) vTaskDelay(pdMS_TO_TICKS(10));
    // Clear every wake source first. Auto light sleep arms a timer wake before each nap and leaves
    // it armed: deep sleep inherited it and woke a second or two later. The lid switches and BOOT
    // are light-sleep GPIO wakes, which also apply in deep sleep. (Nothing below yields, so no
    // light sleep can re-arm the timer before esp_deep_sleep_start.)
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
    const gpio_num_t light_wake[4] = {PIN_FACE1, PIN_FACE2, PIN_FACE3, PIN_BOOT};
    for (int i = 0; i < 4; i++)
        if (light_wake[i] >= 0) gpio_wakeup_disable(light_wake[i]);
#if BOARD_HAS_VBUS_SENSE
    gpio_wakeup_disable(PIN_VBUS_SENSE);
#endif
    // 0.6 x VBUS, its digital level: wake on a change (ext1 levels are per pin on the C6). A wake that finds
    // the opposite level again goes back with the opposite armed (see app_main). Overdischarge: see below.
    // Every LP pad (IO0..IO7) is set for the sleep and held (app_main releases them at every start):
    //   lid switches IO2, IO6, IO7 (to GND, no external pulls): as a wake source, inputs with the LP
    //     pull-up; in overdischarge (USB only) isolated, so a held lid draws no pull-up current
    //   pedals IO0, IO1 (no external pulls, never a wake source), VSYS sense IO3 (divider from the switched
    //     VSYS): isolated
    //   PWR_EN IO5: driven high and held while charging (charge_hold), else isolated (its 100k pull-down
    //     holds it low), input, output and pulls all off
    //   VBUS sense IO4: input with no pulls, its 100k/150k divider sets the level
    // (IO8's 10k pull-up is external and it isn't an LP pad.)
#if CONFIG_BOARD_B43
    const gpio_num_t iso[3] = {PIN_PEDAL1, PIN_PEDAL2, PIN_VSYS_SENSE};
    for (int i = 0; i < 3; i++) rtc_gpio_isolate(iso[i]);
#endif
#if BOARD_HAS_PWR_EN
    if (charge_hold()) {
        // Charging: PWR_EN held high (USB going wakes it, and then it's let go). Raised the one way every rise
        // goes (a no-op if it's high already), then the pad frozen as it is: on the C6 an LP pad's hold
        // (LP_AON gpio_hold0) keeps its function, output, level and drive through deep sleep, so there's no
        // switch to the RTC mux, which could let it dip and rise hard again.
        pwr_en_write(true);
        gpio_hold_en(PIN_PWR_EN);
    } else {
        pwr_en_write(false);
        rtc_gpio_isolate(PIN_PWR_EN);
    }
#endif
#if BOARD_HAS_VBUS_SENSE
    rtc_gpio_init(PIN_VBUS_SENSE);
    rtc_gpio_set_direction(PIN_VBUS_SENSE, RTC_GPIO_MODE_INPUT_ONLY);
    rtc_gpio_pullup_dis(PIN_VBUS_SENSE);
    rtc_gpio_pulldown_dis(PIN_VBUS_SENSE);
    rtc_gpio_hold_en(PIN_VBUS_SENSE);
#endif
    const gpio_num_t face[3] = {PIN_FACE1, PIN_FACE2, PIN_FACE3};
    uint64_t mask = 0, closed = 0;
    for (int i = 0; i < 3 && BOARD_LID_WAKES_DEEP; i++) {
        if (press_wake && pin_low(face[i])) closed |= 1ULL << face[i];
        if (press_wake) {
            rtc_gpio_init(face[i]);
            rtc_gpio_set_direction(face[i], RTC_GPIO_MODE_INPUT_ONLY);
            rtc_gpio_pullup_en(face[i]);
            rtc_gpio_pulldown_dis(face[i]);
            rtc_gpio_hold_en(face[i]);
            mask |= 1ULL << face[i];
        } else {
            rtc_gpio_isolate(face[i]);
        }
    }
    if (ship && s_ship_next == SHIP_HOLD && !closed) s_ship_next = SHIP_DEAF;  // (let go just now)
    if (ship && s_ship_next == SHIP_HOLD) mask = closed;
    if (ship && s_ship_next >= SHIP_DEAF) mask = closed = 0;
    if (mask & ~closed) esp_sleep_enable_ext1_wakeup_io(mask & ~closed, ESP_EXT1_WAKEUP_ANY_LOW);
    if (closed) esp_sleep_enable_ext1_wakeup_io(closed, ESP_EXT1_WAKEUP_ANY_HIGH);
    if (ship && s_ship_next != SHIP_WAIT) {
        int32_t left = (int32_t)(s_ship_until - lp_now_ms());
        esp_sleep_enable_timer_wakeup((uint64_t)(left < 10 ? 10 : left > SHIP_HOLD_MS ? SHIP_HOLD_MS : left) * 1000);
    }
    s_lid_step = ship ? s_ship_next : SHIP_WAIT;
    s_lid_closed = (uint32_t)closed;
    s_lid_bounces = s_ship_bounces;
    s_lid_until = s_ship_until;
    s_lid_check = lid_seal();
    // The awake LED (IO23) keeps its level through deep sleep: off, or it stays lit (a few mA) all night.
#if BOARD_HAS_STAT_LED
    gpio_set_level(PIN_STAT_LED, STAT_LED_LEVEL(0));
#endif
    if (kind == DEEP_OVER) {
        // One wake only. With USB: the timer, and not USB (USB betrayal: see OVER_RETRY_MS; a supply that
        // reads high but can't charge can't keep waking it). Without: USB appearing, or the timer after a USB that came and went (a flickering supply).
        uint32_t t = s_over_timer_ms ? s_over_timer_ms : on_usb() ? OVER_RETRY_MS : 0;
        if (t) esp_sleep_enable_timer_wakeup((uint64_t)t * 1000);
#if BOARD_HAS_VBUS_SENSE
        else esp_sleep_enable_ext1_wakeup_io(1ULL << PIN_VBUS_SENSE, ESP_EXT1_WAKEUP_ANY_HIGH);
#endif
    } else {
#if BOARD_HAS_VBUS_SENSE
        esp_sleep_enable_ext1_wakeup_io(1ULL << PIN_VBUS_SENSE, on_usb() ? ESP_EXT1_WAKEUP_ANY_LOW : ESP_EXT1_WAKEUP_ANY_HIGH);
#endif
        if (kind == DEEP_DEAD)
            esp_sleep_enable_timer_wakeup((uint64_t)(s_dead_first ? DEAD_FIRST_MS : on_usb() ? DEAD_USB_CHECK_MS : DEAD_CHECK_MS) * 1000);
        if (kind == DEEP_LOW) esp_sleep_enable_timer_wakeup((uint64_t)LOW_DEEP_CHECK_MS * 1000);
    }
    lp_wdt_set(false);  // (it would cut the deep sleep short)
    mesh_time_save();
    esp_deep_sleep_start();
}

static void ship_sleep(ship_t step, uint32_t until, uint32_t bounces)
{
    s_ship_next = step;
    s_ship_until = until;
    s_ship_bounces = bounces;
    sleep_now(DEEP_SHIP, true);
}
// A wake from shipping by the lid or a step's timer. Returns false for a new press, which goes on once the battery has
// been read; true when it has been held for SHIP_HOLD_MS; and otherwise goes straight back to sleep.
static bool ship_wake(void)
{
    uint32_t t = lp_now_ms(), until = s_lid_until, n = s_lid_bounces;
    bool timer = esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_TIMER, down = any_face_raw();
    ship_t step = (ship_t)s_lid_step;
    if (step == SHIP_HOLD && (timer || (int32_t)(until - t) <= 0)) {
        if (down) return true;
        ship_sleep(SHIP_WAIT, 0, 0);
    }
    if (step == SHIP_HOLD) {
        if (down && n < SHIP_BOUNCES) ship_sleep(SHIP_HOLD, until, n + 1);
        ship_sleep(down ? SHIP_NUMB : SHIP_DEAF, until, 0);
    }
    if (step == SHIP_DEAF && down) ship_sleep(SHIP_HOLD, t + SHIP_HOLD_MS, 0);  // (pressed again meanwhile: from now)
    if (step >= SHIP_DEAF) ship_sleep(SHIP_WAIT, 0, 0);
    if (s_lid_closed & (uint32_t)esp_sleep_get_ext1_wakeup_status()) ship_sleep(down ? SHIP_NUMB : SHIP_WAIT, t + SHIP_HOLD_MS, 0);
    return false;
}
// Held for long enough: "LEt gO", then "tAP 3", "tAP 2", "tAP 1", all done in time (SHIP_*) or it's dark again.
static void show_text(const char *a, const char *b)
{
    uint8_t seg[4];
    display_text(seg, a);
    display_set(0, seg, DISP_FULL);
    display_text(seg, b);
    display_set(1, seg, DISP_FULL);
}
static bool ship_handshake(void)
{
    periph_power(true);
    show_text(" LEt", " gO ");
    uint32_t from = now_ms();
    if (!lid_wait(false, SHIP_GO_MS)) return false;
    uint32_t go = now_ms(), end = go + SHIP_TAPS_MS;
    if ((int32_t)(end - (from + SHIP_ALL_MS)) > 0) end = from + SHIP_ALL_MS;
    if (go - from < ASK_GO_MIN_MS) lid_wait(true, ASK_GO_MIN_MS - (go - from));  // (or till the first tap)
    for (int left = ASK_TAPS; left > 0; left--) {
        char b[5] = "    ";
        b[3] = (char)('0' + left);
        show_text(" tAP", b);
        for (int k = 0; k < 2; k++) {  // pressed, let go
            int32_t ms = (int32_t)(end - now_ms());
            if (ms <= 0 || !lid_wait(k == 0, (uint32_t)ms)) return false;
        }
    }
    return true;
}

// "bAtt" / "Lo" for 3 s at the lowest brightness, quietly, then deep sleep.
static void show_low_and_sleep(deep_t kind)
{
    periph_power(true);
    uint8_t a[4], b[4];
    display_text(a, "bAtt");
    display_text(b, "  Lo");
    display_set(0, a, 1);
    display_set(1, b, 1);
    vTaskDelay(pdMS_TO_TICKS(3000));
    deep_sleep(kind);
}

// The deep sleep for the battery as it is now, if it wants one (on USB too). Off: from low down.
// On or auto-off: from dead down.
static int batt_deep(bool off)
{
    batt_level_t l = batt_level();
    if (l >= BATT_DEAD) return DEEP_DEAD;  // (overdischarge only after a run of readings: deep_sleep; a press there shows "bAtt Lo")
    if (off && (l == BATT_LOW || s_radio_block || (!on_usb() && long_off()))) return DEEP_LOW;  // (radio blocked: rec_*)
    return -1;
}

// s_pwr_unset: from the start-up's placeholder (s_pwr = PWR_PEEK, nothing set up) until the first transition done.
// The first power_set runs even to PWR_PEEK: a press or USB waking it from deep sleep asks for a peek, which used to
// return at once ("already peek"), so nothing was powered or shown and it went back to sleep when let go (since
// 43486d8, 2026-11-22; design/notes/startup-fault-investigation-notes.md, open item 2).
static bool s_pwr_unset;
// The LP watchdog (RWDT), armed while on, peeking or auto-off, fed every loop pass (the loop runs at least once a
// second then): a button whose loop stops for LP_WDT_MS is reset, light sleep included (the timer groups' watchdogs
// stop with the clocks; 2026-12-10 one froze 12 min into light sleep, deaf to taps, and stayed so for 10 min until
// a replug). Its reset keeps RTC RAM, so the diag record says where it stopped. Off, the loop sleeps up to an hour:
// not armed. (IDF arms it around each light sleep's entry and exit only when it isn't already enabled.)
#define LP_WDT_MS 15000
static bool s_lp_wdt;
static void lp_wdt_set(bool on)
{
    wdt_hal_context_t w = RWDT_HAL_CONTEXT_DEFAULT();
    wdt_hal_write_protect_disable(&w);
    if (on && !s_lp_wdt) {
        wdt_hal_init(&w, WDT_RWDT, 0, false);
        wdt_hal_config_stage(&w, WDT_STAGE0, (uint32_t)((uint64_t)LP_WDT_MS * rtc_clk_slow_freq_get_hz() / 1000),
                             WDT_STAGE_ACTION_RESET_SYSTEM);
        wdt_hal_enable(&w);
    } else if (!on && s_lp_wdt) {
        wdt_hal_disable(&w);
    }
    s_lp_wdt = on;
    if (on) wdt_hal_feed(&w);
    wdt_hal_write_protect_enable(&w);
}

static void power_set(pwr_t to, uint32_t now)
{
    if (to == s_pwr && !s_pwr_unset) return;
    pwr_t from = s_pwr;
    s_ask.on = false;
    // Dead (0 %): it won't turn on, only peek.
    if ((to == PWR_ON || to == PWR_AUTO) && batt_level() >= BATT_DEAD) {
        ESP_LOGW(TAG, "battery %d mV: too low to turn on", s_batt_mv);
        if (from == PWR_PEEK) s_batt_until = now + BATT_SHOW_MS;
        return;
    }
    ESP_LOGI(TAG, "power %s -> %s", PWR_NAME[from], PWR_NAME[to]);
    diag_ev(DEV_PWR, (uint8_t)from, (uint16_t)to);
    if (to == PWR_ON) intent_set(INTENT_ON);
    if (to == PWR_ON || to == PWR_AUTO) game_flash_clear();  // the live state is the truth again
    if (to == PWR_OFF && (from == PWR_ON || from == PWR_AUTO)) {
        intent_set(INTENT_OFF);
        off_since_mark();
    }
    if (to == PWR_OFF) {
        // Saved as off before the off sound: a reset during it (a brown-out on a loud sound) must come
        // back off, not as the last loop pass left it (on).
        game_save_as(PWR_OFF);
    }
    if (to == PWR_OFF || to == PWR_AUTO) {
        if (s_periph_on && to == PWR_OFF && from != PWR_AUTO) {
            AUDIO_PLAY(SLOT_EVENT, SND_OFF);
            vTaskDelay(pdMS_TO_TICKS(550));
        }
        periph_power(false);
        s_batt_until = s_ident_until = s_ident_len = 0;
        s_next_batt_check = now + 10000;  // off: first check soon, then hourly (auto-off reads it at each flash)
        s_low_readings = 0;
        if (to == PWR_AUTO) {
            ble_set_slow(false);  // still in the network, as when on
            mesh_set_off(false);
            s_next_flash = now + AUTO_FLASH_EVERY_MS;
            s_flash_until = 0;
        } else {
            ble_set_slow(true);
            mesh_set_off(true);
            game_save_flash();  // (the RTC copy was saved as off above)
        }
    } else {
        periph_power(true);
        audio_set_allowed(batt_level() < BATT_DEAD);  // (already powered mid auto-off flash, with the speaker held off)
        s_flash_until = 0;
        ble_set_slow(false);
        mesh_set_off(false);
        if (BOARD_HAS_VSYS_SENSE) s_vsys_mv = sense_vsys_mv();
        batt_loaded(s_vsys_mv, now);
        if (to == PWR_PEEK) {
            s_peek_presses = 0;
            s_peek_hold = false;
            s_batt_until = now + BATT_SHOW_MS;
            AUDIO_PLAY(SLOT_EVENT, SND_BATT);
        } else {
            if (from != PWR_AUTO) startup_test();  // back from auto-off: as if it had stayed on
            activity(now);
            s_next_batt_warn = now;
        }
    }
    s_pwr = to;
    s_pwr_unset = false;
    wake_log_went(to == PWR_ON ? WENT_ON : to == PWR_PEEK ? WENT_PEEK : to == PWR_OFF ? WENT_OFF : WENT_AUTO);
}

static void line_wake(uint32_t now)
{
    if (s_pwr == PWR_AUTO) {
        ESP_LOGI(TAG, "auto-off: the line, back on");
        power_set(PWR_ON, now);
    }
    activity(now);
}

// Switched off by someone (the lid, BOOT, the page, shipping): the clocks stop, also when it was already off or peeking.
// Off after an idle time, or back to off after a peek, is power_set alone: they run on, as in auto-off.
static void switch_off(uint32_t now)
{
    if (game_mode() != MODE_TEAMS) s_running = false;
    power_set(PWR_OFF, now);
}

static uint32_t auto_off_ms(void)
{
    uint32_t ms = s_cfg.auto_off_min ? s_cfg.auto_off_min * 60000u : 0;
    if (batt_level() == BATT_LOW && (!ms || ms > LOW_AUTO_OFF_MS)) ms = LOW_AUTO_OFF_MS;
    return ms;
}

// Called every loop pass while on or peeking (after the ADC is read).
static void power_tick_on(uint32_t now)
{
    if (s_periph_on) batt_loaded(s_vsys_mv, now);
    if (s_pwr == PWR_PEEK) {
        // Asked to let go and tap: the taps are counted in the main loop.
        if (s_ask.on && !s_ask.went && !s_face.state) {
            s_ask.went = true;
            s_ask.go = now;
        }
        // Without that: hold to turn on (PEEK_ON_PRESSES also do, in the main loop);
        // otherwise drop back once the battery display ends.
        if (s_peek_hold && s_face.state && input_held_ms(&s_face) >= POWER_ON_HOLD_MS) {
            rec_user_on();
            power_set(PWR_ON, now);
            return;
        }
        // (Not for a lid still held from before the peek: stuck down, it mustn't keep it lit.)
        if ((s_face.state && s_peek_hold) || audio_pcm_playing() || (int32_t)(s_ident_until - now) > 0) s_batt_until = now + 1000;
        if (s_ask.on ? ask_late(now) : (int32_t)(now - s_batt_until) >= 0) {
            // Back to what it was left in: off, or deep sleep for shipping (or off with a low cell).
            power_set(PWR_OFF, now);
            batt_check_rest(now);
            if (s_intent == INTENT_SHIP) deep_sleep(DEEP_SHIP);
            int d = batt_deep(true);
            if (d >= 0) deep_sleep((deep_t)d);
        }
        return;
    }

    uint32_t idle = idle_ms(now);
    s_sparse = s_cfg.sparse_min && idle >= s_cfg.sparse_min * 60000u;
    s_dim = s_cfg.dim_min && idle >= s_cfg.dim_min * 60000u;
    int d = batt_deep(false);
    if (d >= 0) {
        ESP_LOGW(TAG, "battery %d mV (%s): going dark", s_batt_mv, BATT_LEVEL_NAME[batt_level()]);
        show_low_and_sleep((deep_t)d);
    }
    uint32_t ao = auto_off_ms();
    if (ao && idle >= ao && !(countdown_running() && to_win_ms(s_owner) <= AUTO_WAKE_TO_WIN_MS)) {
        ESP_LOGI(TAG, "idle for %lu min: auto-off", (unsigned long)(idle / 60000));
        power_set(PWR_AUTO, now);
        return;
    }
    if (audio_busy()) s_last_sound = now;
    if (batt_level() == BATT_LOW && (int32_t)(now - s_next_batt_warn) >= 0 && now - s_last_sound >= BATT_WARN_QUIET_MS) {
        s_next_batt_warn = now + BATT_WARN_EVERY_MS;
        s_batt_until = now + BATT_WARN_MS;
        AUDIO_PLAY(SLOT_EVENT, SND_BATT);
        ESP_LOGW(TAG, "battery low: %d mV (estimate), %d mV (1 min average)", s_batt_mv, s_batt_avg_mv);
    }
}

// Called every loop pass in auto-off.
static void power_tick_auto(uint32_t now)
{
    // (Only a win that happens in auto-off: a game already over when it went dark mustn't bring
    // it straight back, which it did, every auto-off time.)
    bool won = s_winner >= 0 && (int32_t)(s_win_alarm_until - now) > 0;  // just won (not a game already over)
    if (won || (countdown_running() && to_win_ms(s_owner) <= AUTO_WAKE_TO_WIN_MS)) {
        ESP_LOGI(TAG, "auto-off: %s, back on", won ? "a win" : "the last 5 min of the countdown");
        power_set(PWR_ON, now);
        if (won) s_win_next_sound = now;  // the fanfare was due while the speaker was off: now
        return;
    }
    // The ring and displays, for a moment, so the state can be read from a distance (at the set
    // brightness: idle dimming and the sparse ring don't apply to the flash). The battery is read
    // as it starts, with VSYS just powered and nothing lit yet: close to a rest reading, for free.
    if (s_flash_until && (int32_t)(now - s_flash_until) >= 0) {
        s_flash_until = 0;
        periph_power(false);
    } else if (!s_flash_until && (int32_t)(now - s_next_flash) >= 0) {
        s_next_flash = now + AUTO_FLASH_EVERY_MS;
        periph_power(true);
        audio_set_allowed(false);
        s_flash_until = now + 30 + AUTO_FLASH_MS;  // (30 ms of that is the rails starting)
        if (!s_flash_until) s_flash_until = 1;
        batt_loaded(sense_vsys_mv(), now);
        int d = batt_deep(false);  // (on USB too)
        if (d >= 0) {
            ESP_LOGW(TAG, "auto-off: battery %d mV (%s)", s_batt_mv, BATT_LEVEL_NAME[batt_level()]);
            show_low_and_sleep((deep_t)d);
        }
    }
    uint32_t so = s_cfg.switch_off_min * 60000u;
    if (s_cfg.switch_off_min && idle_ms(now) >= so && !countdown_running()) {
        ESP_LOGI(TAG, "idle for %lu min: off", (unsigned long)(idle_ms(now) / 60000));
        power_set(PWR_OFF, now);
    }
}

// Called on every loop pass while off (the loop only runs on events, and for this check).
static void power_tick_off(uint32_t now)
{
    if ((int32_t)(now - s_next_batt_check) < 0) return;
    batt_check_rest(now);
    int d = batt_deep(true);
    ESP_LOGI(TAG, "off: battery %d mV (%s)", s_batt_mv, BATT_LEVEL_NAME[batt_level()]);
    if (d < 0) {
        s_low_readings = 0;
        s_next_batt_check = now + OFF_BATT_CHECK_MS;
        return;
    }
    if (++s_low_readings < 2) {  // (a second reading a minute later, before a deep sleep)
        s_next_batt_check = now + OFF_RECHECK_MS;
        return;
    }
    deep_sleep((deep_t)d);
}

// Face switches (and BOOT) wake the CPU from light sleep, and the interrupt wakes the
// main loop at once (it otherwise sleeps up to 63 ms when on, 1 s when off). The
// interrupt is level-triggered (needed for light-sleep wake), so it disables
// itself and the loop re-arms it once the switch is open again.
static TaskHandle_t s_main_task;
static const gpio_num_t WAKE_PINS[4] = {PIN_FACE1, PIN_FACE2, PIN_FACE3, PIN_BOOT};

static void face_isr(void *arg)
{
    gpio_intr_disable((gpio_num_t)(intptr_t)arg);
    BaseType_t hp = pdFALSE;
    vTaskNotifyGiveFromISR(s_main_task, &hp);
    portYIELD_FROM_ISR(hp);
}

static void wake_init(void)
{
    s_main_task = xTaskGetCurrentTaskHandle();
#if BOARD_HAS_VBUS_SENSE
    // A pin's interrupt stays armed through a software restart, for the level it wasn't at then. USB plugged or
    // unplugged since (in the update loader, say) has it firing already, and with no handler yet nothing would stop it:
    // the start hung in the line below until the watchdog (3D42, 2026-12-29). The other pins are disarmed by inputs_init.
    gpio_intr_disable(PIN_VBUS_SENSE);
#endif
    gpio_install_isr_service(0);
    for (int i = 0; i < 4; i++) {
        if (WAKE_PINS[i] < 0) continue;  // (not on this board)
        gpio_wakeup_enable(WAKE_PINS[i], GPIO_INTR_LOW_LEVEL);
        gpio_isr_handler_add(WAKE_PINS[i], face_isr, (void *)(intptr_t)WAKE_PINS[i]);
        gpio_intr_enable(WAKE_PINS[i]);
    }
    // VBUS sense too, on either edge (armed for the level it isn't at): USB going while off must reach
    // the loop at once, not at its next hourly pass, or PWR_EN (held for charging) stays on on the cell.
#if BOARD_HAS_VBUS_SENSE
    gpio_isr_handler_add(PIN_VBUS_SENSE, face_isr, (void *)(intptr_t)PIN_VBUS_SENSE);
#endif
    esp_sleep_enable_gpio_wakeup();
}

static uint8_t s_release_armed;  // the WAKE_PINS (a bit each) that wake it on opening
static void wake_rearm(void)
{
    // Off, with the lid held (counting towards a peek, held on after that, or from switching it off): the closed
    // switches wake it on opening instead. Armed for closed, every light sleep would end at once, over and over, for
    // as long as it's held (thousands of wakes a hold), and once let go the next press might not be noticed.
    bool by_release = s_pwr == PWR_OFF && s_face.state;
    for (int i = 0; i < 4; i++) {
        if (WAKE_PINS[i] < 0) continue;
        bool open = gpio_get_level(WAKE_PINS[i]), high = !open && by_release && i <= IN_FACE3;
        if (high != ((s_release_armed >> i) & 1)) {
            gpio_wakeup_enable(WAKE_PINS[i], high ? GPIO_INTR_HIGH_LEVEL : GPIO_INTR_LOW_LEVEL);
            s_release_armed ^= 1 << i;
        }
        if (open || high) gpio_intr_enable(WAKE_PINS[i]);
    }
#if BOARD_HAS_VBUS_SENSE
    gpio_wakeup_enable(PIN_VBUS_SENSE, gpio_get_level(PIN_VBUS_SENSE) ? GPIO_INTR_LOW_LEVEL : GPIO_INTR_HIGH_LEVEL);
    gpio_intr_enable(PIN_VBUS_SENSE);
#endif
}

static uint8_t state_flags(uint32_t now)
{
    return (uint8_t)((s_running ? 1 : 0) | (s_winner >= 0 ? 2 : 0) | (s_game_paused ? 4 : 0) |
                     (s_face.state ? 8 : 0) | ((int32_t)(s_ident_until - now) > 0 ? 16 : 0) |
                     (on_usb() ? 32 : 0) | (audio_pcm_playing() ? 64 : 0));
}
static uint8_t state_flags2(void)
{
    return (uint8_t)((s_dim ? 1 : 0) | (s_sparse ? 4 : 0) |
                     (batt_level() >= BATT_LOW ? 2 : 0));
}
// Phones (and anything else not a button) connected to this button.
// Pages linked to this button: links whose hello said so (ble.c's link kind). Until 2026-12-20 it was every
// connection less the button links heard from lately, so a button link still forming or quiet counted as a phone.
static int phone_links(void) { return ble_phone_links(); }

static void publish_state(uint32_t now)
{
    bool held = s_face.state;
    uint32_t hm = input_held_ms(&s_face);
    state_pkt_t p = {
        .version = PROTO_VERSION,
        .flags = state_flags(now),
        .owner = (int8_t)s_owner,
        .winner = (int8_t)s_winner,
        .target = (int8_t)(held ? s_hold_target : capture_target()),
        .hold_stage = (uint8_t)(held ? s_hold_stage : 0),
        .held_ms = (uint16_t)(hm > 65535 ? 65535 : hm),
        .time_ms = {s_val[0], s_val[1]},
        .reset_reason = (uint8_t)s_restart_reason,
        .boots = s_boot_count,
        .power = (uint8_t)s_pwr,
        .flags2 = state_flags2(),
        .batt_mv = (uint16_t)batt_now_mv(),
        .vsys_mv = (uint16_t)s_vsys_mv,
        .vbus_mv = (uint16_t)s_vbus_mv,
        .batt_pct = (int16_t)batt_percent(batt_now_mv()),
        .connections = (uint8_t)phone_links(),
        .uptime_s = since_restart_s(),
    };
    ble_publish_state(&p, sizeof p);
}

static void factory_reset(uint32_t now)
{
    config_t d;
    config_defaults(&d);
    d.ftm_offset_cm = s_cfg.ftm_offset_cm;  // (a measurement of this board, not a setting to restore)
    sched_copy(&d, &s_cfg);  // (the network's radio schedule, not this button's)
    memset(&s_line, 0, sizeof s_line);  // out of any line too (apply_config publishes that with the defaults)
    config_blob_save("line2", &s_line, sizeof s_line);
    apply_config(&d, now);
    game_reset(now);
    diag_clear();  // the diagnostics start clean with the settings
    wake_log_clear();
    AUDIO_PLAY(SLOT_EVENT, SND_FACTORY);
    ESP_LOGI(TAG, "default settings restored");
}

static int32_t rd_i32(const uint8_t *p) { return (int32_t)(p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24); }

static uint32_t rd_u32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static void identify_start(uint32_t now, uint32_t ms)  // the flashes (the beeps: identify_sound)
{
    s_ident_len = 0;
    s_ident_from = now;
    s_ident_until = now + ms;
}

static void identify_sound(uint32_t ms)
{
    int notes = (int)(ms / 250) * 2;
    if (notes > IDENT_NOTES) notes = IDENT_NOTES;
    audio_play(SLOT_EVENT, s_ident, notes);
}

// A command's start time (network ms, low 32 bits): how long until then, and when that is on this button's
// esp_timer, for audio_start_at (0: none, already past, or more than 5 s away).
static int64_t net_start_us(uint32_t net, int32_t *wait_ms)
{
    int32_t w = (int32_t)(net - (uint32_t)mesh_net_ms64());
    *wait_ms = w;
    return w > 0 && w <= 5000 ? esp_timer_get_time() + (int64_t)w * 1000 : 0;
}

// ---------------------------------------------------------------- timeline
// Everything this button says about itself is an event (design/event-sync.md): into the timeline log (see
// tlog.h, and design/lines-timeline.md), from where every event crosses every link. Each is stamped with
// network ms, unique to the ms (one in the same ms goes 1 ms later). The game state's come from comparing it
// with what was last logged (tl_watch), so every path that changes it is covered; the page rebuilds the state
// from them by the same rules as below. A snapshot (the whole game state, then the settings, the line, the status,
// the connections and the place, so a reader can start at one) is written at a start, a settings change, a line
// change, a hold to pause, a rewind, and before an event when the last one is 30 min old (in place of the event, if
// it's one a snapshot brings with it). The types are mirrored in
// docs/index.html (EV) and design/ble-protocol.md, "Events"; docs/demo.js writes them too.
enum {
    EV_CAPTURE = 1,   // i8 team, u16 ms since it was taken (a hold): owner, and running, out of any game pause
    EV_OWNER = 2,     // i8 owner, u16 admin: owner set by an admin
    EV_CLOCK = 3,     // u8 team, i32 ms, u16 admin: a clock set (or added to) by an admin, the value after
    EV_RUN = 4,       // u8 running, u16 admin (0: on the button)
    EV_GPAUSE = 5,    // u8 paused, u8 was running, u16 admin: a game pause (stops it) or resume (runs it if it was)
    EV_WIN = 6,       // i8 winner (-1: undone): a win stops it
    EV_PRESS = 7,     // i8 target, u8 flags (bit0 denied by a line, bit1 game paused, bit2 won): the lid pressed
    EV_RESULT = 8,    // u16 ms held, u8 stage reached (0 build, 1 capture point, 2 pause, 3 reset, 4 off), u8 RES_*
    EV_POWER = 9,     // u8 power (0 on, 1 peek, 2 off, 3 auto-off)
    EV_BOOT = 10,     // u8 reset reason, u32 boots since power-on
    EV_JUMP = 11,     // ms network time jumped forward (out of any running clock's time): u32, or u64 when it
                      // doesn't fit (anything added later goes after a full 8 bytes). Logged at the time before
                      // the jump, so it applies to every event before it in the log
    EV_STAGE = 12,    // u8 stage reached while still held (as EV_RESULT), u16 ms held: not final until the result
    EV_SETTINGS = 13, // config_t
    EV_LINE = 14,     // u16 id (0: none), u8 type, u8 ends, u16 retake s, u16 advance s, u8 start (its team
                      // after a reset: 0 uncaptured, 1, 2), u8 n, n x u16 members
    EV_STATUS = 15,   // u8 flags (bit0 USB, 1 dimmed, 2 sparse, 3 battery low), i8 battery %, u16 battery mV,
                      // u16 VSYS mV, u16 VBUS mV, u16 awake per mille, u8 phones, u8 255 (until 2026-12-31 the number
                      // of links, and then the links as in EV_CONNS), i8 chip temperature in deg C (-128: no reading)
    EV_ACTION = 16,   // (a page's) u16 target (MESH_ALL: every button), u8 ACT_*, then the command or the settings
    EV_PROPOSE = 17,  // u16 id, u8 n, n x u16: the line this button proposes, forming one (see form_update)
    EV_CONFIRM = 18,  // u16 id, u8 n, n x u16: its proposal won, and this is the line, final (latecomers included)
    EV_PLACE = 19,    // u8 mode (PLACE_*), u8 flags (PLACE_HAS_POS, PLACE_FTM, PLACE_XY), i32 x, i32 y (cm east and
                      // north of the map's origin, which only the phones hold: no location is ever stored here),
                      // u8[6] its Wi-Fi SoftAP MAC (the FTM responder's): where the map has it (design/map.md)
    EV_RESET = 20,    // the game reset (from 2026-12-31; before, a snapshot, cause 2): i8 owner, u8 flags and i32 x2
                      // clocks as in a snapshot, u32 owned since, u16 admin (0: a hold, whose result says so)
    EV_CONNS = 21,    // u8 n, n x (u16 node, i8 RSSI, u8 PHY), by node id: its links to other nodes, when one comes
                      // or goes (from 2026-12-31; before, in the status)
};
enum { ACT_OP = 0, ACT_CONFIG = 1 };
#define ADMIN_DIRECT 0xFFFF  // a command from a page connected straight to the characteristic
#define TL_SNAP_EVERY_MS (30 * 60 * 1000)
#define TL_JUMP_MIN_MS 1000      // jumps are added up until they come to this
#define TL_BATT_EVERY_MS 60000   // the battery is logged at most this often (unless something else changed)
#define TL_BATT_STEP 2           // ... when the percent has moved this far, or the low warning came or went
#define TL_TEMP_STEP 5           // the temperature (deg C) when it has moved this far, at most every TL_TEMP_EVERY_MS
#define TL_TEMP_EVERY_MS 180000  // (and in every status logged anyway)
#define ACT_HISTORY_MS 60000     // actions from before this button's start (less this) were before it was here
#define IDENT_LATE_MS 3000       // identifying one button: not after this (a late flash can be taken for another)
// An action that reaches a button later than this (it was out of the network) isn't carried out: 2 min for what takes
// a button out of the game or is only for the moment (act_brief), else 30 min.
#define ACT_BRIEF_MS (2 * 60 * 1000)
#define ACT_LATE_MS (30 * 60 * 1000)
static bool s_tl_on;           // logging (from when the network has started and this button's id is known)
static int64_t s_tl_last, s_tl_snap;
static int64_t s_tl_jump;
static int s_tl_pend = -1;     // a snapshot waiting for a hold's result (its cause), or -1
static bool s_tl_pend_reset;   // a reset waiting for it (after that snapshot)
static int64_t s_act_from;     // actions (admin events) from before this aren't for this button: history
static uint16_t s_cmd_admin;   // the admin whose action is being carried out (0: none)
static struct {
    int owner, winner, pwr;
    bool running, gp;
} s_tl;  // the state as logged
static struct {
    uint8_t flags, phones, n;
    int pct, temp;
    uint16_t nb[MESH_MAX_NEIGHBOURS];  // (as in EV_CONNS)
    uint32_t batt_at, temp_at;
    int64_t net_at;  // network ms it was logged at
    bool done;
} s_tl_st;  // the status as logged
// A status at least this often (network time), so the radio schedule's network never lets a node here expire (it
// counts statuses no older than 30 min: ftm.c): 30 s to spare for it to spread. (A forward jump of network time of
// that much or more brings one at once, like any other wait running out.)
#define TL_STATUS_EVERY_MS (29 * 60 * 1000 + 30 * 1000)

static void wr16le(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v, p[1] = (uint8_t)(v >> 8); }
static void wr32le(uint8_t *p, uint32_t v) { wr16le(p, v), wr16le(p + 2, v >> 16); }
static uint16_t rd_u16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static uint16_t tl_admin(void) { return s_cmd_admin; }
static void peer_event(uint16_t origin, int64_t t, uint8_t type, const uint8_t *pl, uint8_t n);

static void take_jumps(void);
static void tl_put(uint8_t type, const uint8_t *pl, uint8_t n);
// A network time jump is logged before anything else is, at the time it was before the jump (the clock as it would
// read without it), so in the log it comes after every event from before the jump and before every one from after
// it: it applies to everything logged before it. (A snapshot it needs first, after a long quiet, is at that time
// too; the first event after a jump of over TL_SNAP_EVERY_MS brings a snapshot at the new time.) 4 bytes when the
// jump fits in 32 bits, else 8.
static int64_t s_tl_at;  // a stamp to log at instead of now (0: now): the jump's old time, while it's logged
static void tl_jump_first(void)
{
    take_jumps();
    if (s_tl_jump < TL_JUMP_MIN_MS) return;
    int64_t j = s_tl_jump;
    s_tl_jump = 0;
    uint8_t b[8];
    wr32le(b, (uint32_t)j);
    wr32le(b + 4, (uint32_t)((uint64_t)j >> 32));
    s_tl_at = mesh_net_ms64() - j;
    tl_put(EV_JUMP, b, j > (int64_t)UINT32_MAX ? 8 : 4);
    s_tl_at = 0;
}

static void tl_put(uint8_t type, const uint8_t *pl, uint8_t n)
{
    if (!s_tl_on) return;
    if (!s_tl_at) tl_jump_first();
    int64_t t = s_tl_at ? s_tl_at : mesh_net_ms64();
    if (t <= s_tl_last) t = s_tl_last + 1;
    if (type != TLOG_SNAP && (!s_tl_snap || t - s_tl_snap > TL_SNAP_EVERY_MS)) {
        int64_t was = s_tl_snap;
        tl_snapshot(SNAP_PERIODIC);
        bool in_it = type == EV_SETTINGS || type == EV_LINE || type == EV_STATUS || type == EV_CONNS || type == EV_PLACE;
        if (in_it && s_tl_snap != was) return;  // (the snapshot has just said it; during a hold it waits, so it hasn't)
        t = s_tl_last + 1 > t ? s_tl_last + 1 : t;
    }
    s_tl_last = t;
    if (type == TLOG_SNAP) s_tl_snap = t;
    if (!tlog_add(mesh_id(), t, type, pl, n)) ESP_LOGW(TAG, "timeline: event %u not logged", type);
    peer_event(mesh_id(), t, type, pl, n);  // (this button's own entry: forming a line counts it too)
}

static void tl_settings(void) { tl_put(EV_SETTINGS, (const uint8_t *)&s_cfg, sizeof s_cfg); }

// Where the map has this node (set from the page, kept in NVS), and whether and how it can be ranged.
// The position is cm east and north of the map's origin (PLACE_XY), which the phones hold, so nothing here says
// where on earth it is.
typedef struct __attribute__((packed)) {
    uint8_t mode, flags;
    int32_t x, y;
} place_t;
static place_t s_place;
static void tl_place(void)
{
    uint8_t b[16];
    b[0] = s_place.mode;
    b[1] = (uint8_t)((s_place.flags & (PLACE_HAS_POS | PLACE_XY)) | (s_cfg.scan_flags & CONFIG_FTM ? PLACE_FTM : 0));
    wr32le(b + 2, (uint32_t)s_place.x);
    wr32le(b + 6, (uint32_t)s_place.y);
    ftm_softap_mac(b + 10);
    tl_put(EV_PLACE, b, sizeof b);
}
static void tl_line(void)
{
    uint8_t b[11 + 2 * LINE_MEMBERS];
    line_t l = s_line;
    if (!in_line()) memset(&l, 0, sizeof l);
    wr16le(b, l.id);
    b[2] = l.type;
    b[3] = l.ends;
    wr16le(b + 4, l.retake_s);
    wr16le(b + 6, l.advance_s);
    b[8] = l.start;
    b[9] = l.n;
    for (int k = 0; k < l.n; k++) wr16le(b + 10 + 2 * k, l.members[k]);
    tl_put(EV_LINE, b, (uint8_t)(10 + 2 * l.n));
}
static void tl_propose(uint16_t id, const uint16_t *ids, int n)
{
    uint8_t b[3 + 2 * LINE_MEMBERS];
    if (n > LINE_MEMBERS) n = LINE_MEMBERS;
    wr16le(b, id);
    b[2] = (uint8_t)n;
    for (int k = 0; k < n; k++) wr16le(b + 3 + 2 * k, ids[k]);
    tl_put(EV_PROPOSE, b, (uint8_t)(3 + 2 * n));
}
// The winning proposer, at the end of its "LinE" display: the line as it has it now is final.
static void tl_confirm(void)
{
    uint8_t b[3 + 2 * LINE_MEMBERS];
    wr16le(b, s_line.id);
    b[2] = s_line.n;
    for (int k = 0; k < s_line.n; k++) wr16le(b + 3 + 2 * k, s_line.members[k]);
    tl_put(EV_CONFIRM, b, (uint8_t)(3 + 2 * s_line.n));
    ESP_LOGI(TAG, "line %c confirmed: %d members", line_letter(s_line.id), s_line.n);
}

// The links to other nodes, logged when one comes or goes. force: now, whatever they are.
static void tl_conns(bool force)
{
    if (!s_tl_on) return;
    uint8_t b[1 + 4 * MESH_MAX_NEIGHBOURS];
    uint16_t ids[MESH_MAX_NEIGHBOURS];
    int8_t rssi[MESH_MAX_NEIGHBOURS];
    uint8_t phy[MESH_MAX_NEIGHBOURS];
    int n = mesh_neighbours(ids, rssi, phy);
    for (int i = 1; i < n; i++)  // by id, so the order they came up in isn't a change
        for (int k = i; k > 0 && ids[k] < ids[k - 1]; k--) {
            uint16_t id = ids[k];
            int8_t r = rssi[k];
            uint8_t p = phy[k];
            ids[k] = ids[k - 1], rssi[k] = rssi[k - 1], phy[k] = phy[k - 1];
            ids[k - 1] = id, rssi[k - 1] = r, phy[k - 1] = p;
        }
    if (!force && n == s_tl_st.n && memcmp(ids, s_tl_st.nb, n * sizeof ids[0]) == 0) return;
    s_tl_st.n = (uint8_t)n;
    memcpy(s_tl_st.nb, ids, n * sizeof ids[0]);
    b[0] = (uint8_t)n;
    for (int k = 0; k < n; k++) {
        wr16le(b + 1 + 4 * k, ids[k]);
        b[3 + 4 * k] = (uint8_t)rssi[k];
        b[4 + 4 * k] = phy[k];
    }
    tl_put(EV_CONNS, b, (uint8_t)(1 + 4 * n));
}

// Status, logged when it changes: USB, dimmed, half the LEDs, the low battery warning and the phones; the battery
// when its percent has moved (at most once a minute). force: now, whatever it is.
static int phone_links(void);
static void tl_status(bool force)
{
    if (!s_tl_on) return;
    uint8_t b[13];
    // Bits 4-5, from 2026-12-24: its ranging (ftm.h FTM_ST_*), for the radio schedule.
    uint8_t ftm = (s_cfg.scan_flags & CONFIG_FTM) && (s_pwr == PWR_ON || s_pwr == PWR_AUTO)
                      ? (s_place.mode == PLACE_MOBILE ? FTM_ST_MOBILE : FTM_ST_FIXED) : FTM_ST_NO;
    uint8_t flags = (uint8_t)((on_usb() ? 1 : 0) | (s_dim ? 2 : 0) | (s_sparse ? 4 : 0) | (batt_level() >= BATT_LOW ? 8 : 0) |
                              ftm << 4);
    int phones = phone_links(), pct = batt_percent(batt_now_mv());
    uint32_t now = now_ms();
    bool change = !s_tl_st.done || flags != s_tl_st.flags || phones != s_tl_st.phones;
    int temp = s_temp_c;
    bool batt = (pct - s_tl_st.pct >= TL_BATT_STEP || s_tl_st.pct - pct >= TL_BATT_STEP) && now - s_tl_st.batt_at >= TL_BATT_EVERY_MS;
    bool hot = temp != TEMP_NONE && (s_tl_st.temp == TEMP_NONE || abs(temp - s_tl_st.temp) >= TL_TEMP_STEP) &&
               now - s_tl_st.temp_at >= TL_TEMP_EVERY_MS;
    int64_t net = mesh_net_ms64();
    bool due = net >= 0 && s_tl_st.done && net - s_tl_st.net_at >= TL_STATUS_EVERY_MS;
    if (!force && !change && !batt && !hot && !due) return;
    s_tl_st.done = true;
    s_tl_st.net_at = net;
    s_tl_st.flags = flags, s_tl_st.phones = (uint8_t)phones, s_tl_st.pct = pct, s_tl_st.temp = temp;
    s_tl_st.batt_at = s_tl_st.temp_at = now;
    b[0] = flags;
    b[1] = (uint8_t)(int8_t)(pct < -128 ? -128 : pct > 127 ? 127 : pct);
    wr16le(b + 2, (uint32_t)batt_now_mv());
    wr16le(b + 4, (uint32_t)s_vsys_mv);
    wr16le(b + 6, (uint32_t)s_vbus_mv);
    wr16le(b + 8, awake_permille());
    b[10] = (uint8_t)phones;
    b[11] = 255;  // (its links: EV_CONNS)
    b[12] = (uint8_t)(int8_t)temp;
    tl_put(EV_STATUS, b, sizeof b);
}

// cause SNAP_*, flags (bit0 running, bit1 game paused, bit2 was running before it, bit3 fresh, bit4 counts up,
// bit5 in a line), i8 owner, i8 winner, i32 x2 clocks, u8 mode, u8 power, u32 owned since (network ms, low
// bits; 0 unknown), u16 admin (0: on the button). Then the settings, the line, the status, the connections and the
// place, so it's a whole place to start reading from. During a hold, at its result.
static uint8_t tl_state_flags(void)
{
    return (uint8_t)(s_running | s_game_paused << 1 | s_game_was_running << 2 | s_fresh << 3 | (s_cfg.count_up != 0) << 4 |
                     in_line() << 5);
}
static void tl_state_logged(void)
{
    s_tl.owner = s_owner, s_tl.winner = s_winner, s_tl.running = s_running, s_tl.gp = s_game_paused;
}
// The game reset, by itself. During a hold, at its result.
static void tl_reset(void)
{
    if (!s_tl_on) return;
    if (s_tl_hold) {
        if (s_tl_pend == SNAP_HOLD_PAUSE || s_tl_pend == SNAP_PERIODIC) s_tl_pend = -1;  // (the pause on the way here)
        s_tl_pend_reset = true;
        return;
    }
    uint8_t b[16];
    b[0] = (uint8_t)(int8_t)s_owner;
    b[1] = tl_state_flags();
    wr32le(b + 2, (uint32_t)s_val[0]);
    wr32le(b + 6, (uint32_t)s_val[1]);
    // (A new owner's time starts on the next pass, which is now to the ms or so.)
    uint32_t since = s_owner != s_owned_last ? now_ms() | 1 : s_owned_since;
    wr32le(b + 10, s_owner >= 0 && since ? net_of_local(since) | 1 : 0);
    wr16le(b + 14, tl_admin());
    tl_state_logged();
    tl_put(EV_RESET, b, sizeof b);
}
static void tl_snapshot(uint8_t cause)
{
    if (!s_tl_on) return;
    if (s_tl_hold) {
        if (cause != SNAP_PERIODIC || s_tl_pend < 0) s_tl_pend = cause;  // (a periodic one doesn't replace a reset)
        return;
    }
    uint8_t b[20];
    b[0] = cause;
    b[1] = tl_state_flags();
    b[2] = (uint8_t)(int8_t)s_owner;
    b[3] = (uint8_t)(int8_t)s_winner;
    wr32le(b + 4, (uint32_t)s_val[0]);
    wr32le(b + 8, (uint32_t)s_val[1]);
    b[12] = game_mode();
    b[13] = (uint8_t)s_pwr;
    wr32le(b + 14, s_owned_since ? net_of_local(s_owned_since) | 1 : 0);
    wr16le(b + 18, tl_admin());
    tl_state_logged();
    s_tl.pwr = (int)s_pwr;
    tl_put(TLOG_SNAP, b, sizeof b);
    tl_settings();
    tl_line();
    tl_status(true);
    tl_conns(true);
    tl_place();
}

// The lid pressed (in the game, while on): a hold from here to its result.
static void tl_hold(bool press, uint32_t held)
{
    (void)held;
    if (!press) return;
    uint8_t b[2];
    b[0] = (uint8_t)(int8_t)s_hold_target;
    b[1] = (uint8_t)(s_denied | s_hold_gp << 1 | (s_winner >= 0) << 2);
    tl_put(EV_PRESS, b, 2);
    s_tl_hold = s_tl_on;
    s_tl_pend = -1;
    s_tl_pend_reset = false;
}
static void tl_stage(void)
{
    if (!s_tl_hold) return;
    uint8_t b[4];
    uint32_t held = input_held_ms(&s_face);
    b[0] = (uint8_t)s_hold_stage;
    wr16le(b + 1, held > 65535 ? 65535 : held);
    b[3] = s_denied;
    tl_put(EV_STAGE, b, 4);
}
static void tl_watch(uint16_t admin);
// The hold's end: what it did, then the game state it left (a snapshot it held back, and what changed).
static void tl_result(uint32_t held)
{
    if (!s_tl_hold) return;
    s_tl_hold = false;
    bool won = s_snap.winner >= 0;
    uint8_t res = s_hold_stage == HS_BUILD     ? RES_NOTHING
                  : s_hold_stage == HS_CAPTURED ? (s_denied || s_hold_gp || won ? RES_NOTHING : RES_CAPTURE)
                  : s_hold_stage == HS_PAUSED   ? (won ? RES_NOTHING : RES_PAUSE)
                  : s_hold_stage == HS_RESET    ? RES_RESET
                                                : RES_OFF;
    uint8_t b[4];
    wr16le(b, held > 65535 ? 65535 : held);
    b[2] = (uint8_t)s_hold_stage;
    b[3] = res;
    tl_put(EV_RESULT, b, 4);
    int c = s_tl_pend;
    bool rs = s_tl_pend_reset;
    s_tl_pend = -1;
    s_tl_pend_reset = false;
    if (c >= 0 && res != RES_OFF) tl_snapshot((uint8_t)c);  // (held to power off: none of it happened)
    if (rs && res != RES_OFF) tl_reset();
    tl_watch(0);
}

// What changed since it was last logged. admin: whose command changed it (0: on the button). Not during a hold
// (see s_tl_hold).
static void tl_watch(uint16_t admin)
{
    if (!s_tl_on || s_tl_hold) return;
    uint8_t b[4];
    tl_jump_first();  // (a jump with nothing else to log: logged now, so the others hear it soon)
    if (s_owner != s_tl.owner) {
        b[0] = (uint8_t)(int8_t)s_owner;
        if (admin) {
            wr16le(b + 1, admin);
            tl_put(EV_OWNER, b, 3);
        } else {
            // (when it was taken: a hold logs it at its result, which can be a moment later)
            uint32_t ago = s_owned_since ? now_ms() - s_owned_since : 0;
            wr16le(b + 1, ago > 65535 ? 65535 : ago);
            tl_put(EV_CAPTURE, b, 3);
            s_tl.running = true, s_tl.gp = false;  // (what a capture does)
        }
        s_tl.owner = s_owner;
    }
    if (s_winner != s_tl.winner) {
        b[0] = (uint8_t)(int8_t)s_winner;
        tl_put(EV_WIN, b, 1);
        if (s_winner >= 0) s_tl.running = false;
        s_tl.winner = s_winner;
    }
    if (s_game_paused != s_tl.gp) {
        b[0] = s_game_paused, b[1] = s_game_was_running;
        wr16le(b + 2, admin);
        tl_put(EV_GPAUSE, b, 4);
        s_tl.running = s_game_paused ? false : s_game_was_running && s_winner < 0;
        s_tl.gp = s_game_paused;
    }
    if (s_running != s_tl.running) {
        b[0] = s_running;
        wr16le(b + 1, admin);
        tl_put(EV_RUN, b, 3);
        s_tl.running = s_running;
    }
    if ((int)s_pwr != s_tl.pwr) {
        b[0] = (uint8_t)s_pwr;
        tl_put(EV_POWER, b, 1);
        s_tl.pwr = (int)s_pwr;
    }
}

static void peer_line(peer_t *p, uint16_t id, int64_t t)
{
    if (id == p->line_id) return;
    if (p->line_id) p->left_id = p->line_id, p->left_t = t;
    p->line_id = id;
}
// This button's own line, as it's logged: when a member was last put in it (line_drop_gone).
static void line_logged(const uint8_t *pl, int n, int64_t t)
{
    static uint16_t had[LINE_MEMBERS], had_id;
    static int had_n;
    if (n < 10) return;
    uint16_t id = rd_u16(pl);
    int m = pl[9] > LINE_MEMBERS ? LINE_MEMBERS : pl[9];
    if (m > (n - 10) / 2) m = (n - 10) / 2;
    uint16_t now_in[LINE_MEMBERS];
    bool more = id != had_id;
    for (int k = 0; k < m; k++) {
        now_in[k] = rd_u16(pl + 10 + 2 * k);
        more |= !id_in(now_in[k], had, had_n);
    }
    if (more) s_line_set_t = t;
    had_id = id;
    had_n = m;
    memcpy(had, now_in, (size_t)m * sizeof had[0]);
}

// ---- other buttons' events, into s_peers (see "other buttons, from their events" in the lines section)
static void peer_event(uint16_t origin, int64_t t, uint8_t type, const uint8_t *pl, uint8_t n)
{
    peer_t *p = peer_get(origin);
    if (t > p->last_t) p->last_t = t;
    switch (type) {
    case TLOG_SNAP:
        if (n >= 1 && pl[0] == SNAP_ADMIN) p->admin = true;
        if (n < 18 || pl[0] == SNAP_ADMIN) break;
        p->known = true;
        p->owner = (int8_t)pl[2];
        p->winner = (int8_t)pl[3];
        p->running = pl[1] & 1;
        p->stopped_t = p->running ? 0 : t;
        {
            uint32_t st = rd_u32(pl + 14);  // (moved on by the time it wasn't running, so as of the snapshot)
            p->owned_t = st ? t + (int32_t)(st - (uint32_t)t) : 0;
        }
        if (!(pl[1] & 32)) peer_line(p, 0, t);
        break;
    case EV_RESET:
        if (n < 14) break;
        p->owner = (int8_t)pl[0];
        p->winner = -1;
        p->running = pl[1] & 1;
        p->stopped_t = p->running ? 0 : t;
        {
            uint32_t st = rd_u32(pl + 10);  // (as a snapshot's)
            p->owned_t = st ? t + (int32_t)(st - (uint32_t)t) : 0;
        }
        break;
    case EV_CAPTURE:
        if (n < 1) break;
        p->owner = (int8_t)pl[0];
        p->running = true;
        p->stopped_t = 0;
        p->owned_t = t - (n >= 3 ? rd_u16(pl + 1) : 0);
        break;
    case EV_OWNER:
        if (n < 1) break;
        p->owner = (int8_t)pl[0];
        p->owned_t = 0;  // (set by an admin: no lockout)
        break;
    case EV_RUN:
        if (n >= 1) peer_run(p, pl[0], t);
        break;
    case EV_GPAUSE:
        if (n >= 2) peer_run(p, !pl[0] && pl[1] && p->winner < 0, t);
        break;
    case EV_WIN:
        if (n < 1) break;
        p->winner = (int8_t)pl[0];
        if (p->winner >= 0) peer_run(p, false, t);
        break;
    case EV_JUMP:
        if (n >= 4) {  // its earlier stamps, as the later ones are (as the page places them)
            int64_t j = n >= 8 ? (int64_t)((uint64_t)rd_u32(pl + 4) << 32 | rd_u32(pl)) : rd_u32(pl);
            if (p->owned_t) p->owned_t += j;
            if (p->stopped_t) p->stopped_t += j;
            if (p->press_t) p->press_t += j;
            if (p->ep_t) p->ep_t += j;
            if (p->prop_t) p->prop_t += j;
            if (p->left_t) p->left_t += j;
            if (origin == mesh_id() && s_line_set_t) s_line_set_t += j;
        }
        break;
    case EV_PRESS:
        p->press_t = t;
        p->hold = HOLD_HELD;
        p->stage = p->result = 0;
        p->press_team = n >= 1 ? (int8_t)pl[0] : -1;
        p->press_no = n >= 2 && pl[1];
        if (!s_form.on || t <= s_form.until) {
            p->ep_t = t;
            p->ep_hold = HOLD_HELD;
            p->ep_result = 0;
        }
        break;
    case EV_STAGE:
        if (n >= 1 && p->hold == HOLD_HELD) {
            p->stage = pl[0];
            p->stage_ms = now_ms();
            if (n >= 4 && pl[3] & 1) p->press_no = true;
        }
        break;
    case EV_RESULT:
        if (n < 3) break;
        p->hold = HOLD_DONE;
        p->stage = pl[2];
        p->result = n >= 4 ? pl[3] : pl[2] == HS_RESET ? RES_RESET : RES_NOTHING;
        if (p->ep_t == p->press_t) p->ep_hold = HOLD_DONE, p->ep_result = p->result;
        break;
    case EV_BOOT:
        if (p->hold == HOLD_HELD) {  // restarted while held: it never finished
            p->hold = HOLD_DONE;
            p->result = RES_ABANDONED;
            if (p->ep_t == p->press_t) p->ep_hold = HOLD_DONE, p->ep_result = RES_ABANDONED;
        }
        break;
    case EV_LINE:
        if (n < 2) break;
        peer_line(p, rd_u16(pl), t);
        if (origin == mesh_id()) line_logged(pl, n, t);
        break;
    case EV_PROPOSE:
        if (n < 3) break;
        p->prop_t = t;
        p->prop_final = false;
        p->prop_id = rd_u16(pl);
        p->prop_n = pl[2] > LINE_MEMBERS ? LINE_MEMBERS : pl[2];
        if (3 + 2 * p->prop_n > n) p->prop_n = (uint8_t)((n - 3) / 2);
        for (int k = 0; k < p->prop_n; k++) p->prop[k] = rd_u16(pl + 3 + 2 * k);
        break;
    case EV_CONFIRM:
        if (n < 3 || rd_u16(pl) != p->prop_id) break;  // (only its own proposal)
        p->prop_n = pl[2] > LINE_MEMBERS ? LINE_MEMBERS : pl[2];
        if (3 + 2 * p->prop_n > n) p->prop_n = (uint8_t)((n - 3) / 2);
        for (int k = 0; k < p->prop_n; k++) p->prop[k] = rd_u16(pl + 3 + 2 * k);
        p->prop_final = p->conf_new = true;
        p->conf_t = t;
        break;
    case EV_ACTION:
        p->admin = true;
        break;
    case EV_PLACE:
        if (n >= 16) ftm_peer_place(origin, pl + 10);  // (its SoftAP MAC: one per node, whatever its flags)
        break;
    case EV_SETTINGS:  // (config_t; its FTM offset from version 7, for the distance mode; the radio schedule from 11)
        if (n >= offsetof(config_t, ftm_offset_cm) + 2 && pl[0] >= 7)
            ftm_peer_offset(origin, (int16_t)rd_u16(pl + offsetof(config_t, ftm_offset_cm)));
        if (n >= offsetof(config_t, hold_ms) + 2 && pl[0] >= 5 && pl[0] <= CONFIG_VERSION)
            p->hold_ms = rd_u16(pl + offsetof(config_t, hold_ms));
        if (pl[0] >= 11 && n >= sizeof(config_t)) {
            config_t c;
            memcpy(&c, pl, sizeof c);
            ftm_sched_put(c.sched_ms, c.sched_by, c.ftm_dir, c.mesh_phase, c.period_ms, c.tracker_periods, c.mesh_every);
            const config_t *best = s_sched_adopt ? &s_sched_heard : &s_cfg;
            if (origin != mesh_id() && sched_newer(c.sched_ms, c.sched_by, best->sched_ms, best->sched_by)) {
                s_sched_heard = c;
                s_sched_adopt = true;  // (taken on in the game loop: not from inside a timeline replay)
            }
        }
        break;
    case EV_STATUS:  // (its ranging, flags bits 4-5: the radio schedule's network, ftm.c)
        if (n >= 1) ftm_peer_status(origin, t, pl[0] >> 4 & 3);
        break;
    default:
        break;
    }
    if (type == EV_PRESS || type == EV_STAGE || type == EV_RESULT || type == EV_BOOT || type == EV_PROPOSE || type == EV_CONFIRM)
        s_form.dirty = true;
}

// Network time jumps: logged once they come to a second; and an action's time is compared with this button's
// start as the network places it now.
static void take_jumps(void)
{
    int64_t j = mesh_take_jump();
    s_tl_jump += j;
    s_act_from += j;
}

// From when the network starts (this button's id is known): what the log already holds about everyone (from
// each one's latest snapshot), then a snapshot and a boot record.
static void tl_start(void)
{
    s_tl_on = true;
    s_tl_last = tlog_newest(mesh_id());
    s_tl_snap = 0;
    s_tl_jump = 0;  // (the start's own catching up is in the snapshot)
    mesh_take_jump();
    s_act_from = mesh_net_ms64() - ACT_HISTORY_MS;
    uint32_t start = UINT32_MAX;
    for (int s = 0; s < TLOG_ORIGINS; s++) {
        int64_t t;
        uint32_t a = tlog_latest_snap(s, &t);
        if (a && a < start) start = a;
    }
    int count = 0;
    if (start != UINT32_MAX) {
        static tlog_cur_t c;  // (static: big)
        tlog_rec_t r;
        tlog_cur_init(&c, start);
        while (tlog_read(&c, &r))
            if (r.t) peer_event(r.origin, r.t, r.type, r.pl, r.n), count++;
    }
    ESP_LOGI(TAG, "timeline: %d events read back", count);
    tl_snapshot(SNAP_BOOT);
    uint8_t b[5];
    b[0] = (uint8_t)s_restart_reason;
    wr32le(b + 1, s_boot_count);
    tl_put(EV_BOOT, b, 5);
}

static void handle_op(const uint8_t *d, int n, uint32_t now);
// ---- USB debugging (op 26; status on characteristic 11). To find what gets a port the PC marked as failed back
// without a replug: each part of the USB serial/JTAG block by hand. Nothing here is undone by itself except sub 6.
static uint32_t s_usbd_float_until;  // sub 6: D+/D- floating (override, no pulls) until then (0: not)
static uint8_t s_usbd_last[4];        // the last sub and its first arg, and how long ago (s, in the status)
static uint32_t s_usbd_last_at;
static void usb_debug(const uint8_t *a, int n, uint32_t now)
{
    uint8_t sub = a[0], v = n > 1 ? a[1] : 0;
    s_usbd_last[0] = sub;
    s_usbd_last[1] = v;
    s_usbd_last_at = now;
    switch (sub) {
    case 1:  // u8 mode: what USB power does to light sleep (USB_KEEP, USB_FORCE, USB_IGNORE)
        if (v <= USB_IGNORE) s_usb_mode = v;
        ESP_LOGW(TAG, "USB debug: mode %u (0 USB power keeps it awake, 1 always awake, 2 USB power ignored)", s_usb_mode);
        break;
    case 2:  // u8 pulls: 0xFF the override off (the block decides), else override with bit0 D+ up, 1 D+ down, 2 D- up, 3 D- down
        if (v == 0xFF) usb_serial_jtag_ll_phy_disable_pull_override();
        else {
            usb_serial_jtag_pull_override_vals_t p = {.dp_pu = v & 1, .dp_pd = v >> 1 & 1, .dm_pu = v >> 2 & 1, .dm_pd = v >> 3 & 1};
            usb_serial_jtag_ll_phy_enable_pull_override(&p);
        }
        ESP_LOGW(TAG, "USB debug: pulls %02x", v);
        break;
    case 3:  // u8 on: the USB pad (PHY)
        usb_serial_jtag_ll_phy_enable_pad(v);
        ESP_LOGW(TAG, "USB debug: pad %s", v ? "on" : "off");
        break;
    case 4:  // u8 on: the block's bus clock
        PERIPH_RCC_ATOMIC() {
            usb_serial_jtag_ll_enable_bus_clock(v);
        }
        ESP_LOGW(TAG, "USB debug: bus clock %s", v ? "on" : "off");
        break;
    case 5:  // the block reset (its registers to their reset values: D+ pull-up by the block again, pad on)
        PERIPH_RCC_ATOMIC() {
            usb_serial_jtag_ll_enable_bus_clock(true);
            usb_serial_jtag_ll_reset_register();
        }
        ESP_LOGW(TAG, "USB debug: block reset");
        break;
    case 6: {  // u16 ms: D+ and D- floating (no pulls) that long, then the override off: a replug as the PC sees it
        uint16_t ms = n >= 3 ? (uint16_t)(a[1] | a[2] << 8) : 3000;
        usb_bus(false);
        s_usbd_float_until = (now + ms) | 1;
        ESP_LOGW(TAG, "USB debug: off the bus for %u ms", ms);
        break;
    }
    case 7:  // u8 strong: the D+ pull-up's strength (1: about 1.4k, 0: about 2.4k)
        usb_serial_jtag_ll_phy_set_pullup_strength(v);
        ESP_LOGW(TAG, "USB debug: pull-up %s", v ? "strong" : "weak");
        break;
    default:
        ESP_LOGW(TAG, "USB debug: sub %u?", sub);
    }
}

static void usb_debug_tick(uint32_t now)
{
    if (s_usbd_float_until && (int32_t)(now - s_usbd_float_until) >= 0) {
        s_usbd_float_until = 0;
        usb_bus(s_usb_on_bus != 0);
        ESP_LOGW(TAG, "USB debug: back on the bus");
    }
}

// Characteristic 11 (host task): u8 version 1, u8 mode (USB_*), u8 our lock held, u8 USB power (VBUS's level),
// u16 VBUS mV, u32 conf0 (pad, pulls, override...), u8 bus clock on, u8 block in reset, u16 SOF frame number then
// again 3 ms later (they differ: the PC is sending frames), u8 bus reset state, u8 IDF's "connected", u32 int_raw,
// u8 last sub, u8 its arg, u16 s since it (0xFFFF: none), u8 on the bus (usb_lock_update's: from 2026-12-29), u8 0, u32 uptime s.
static size_t usb_debug_read(uint8_t *b, size_t max)
{
    if (max < 32) return 0;
    bool clk = PCR.usb_device_conf.usb_device_clk_en, rst = PCR.usb_device_conf.usb_device_rst_en;
    uint16_t f0 = 0, f1 = 0;
    uint32_t conf0 = 0, raw = 0;
    uint8_t bus_rst = 0;
    if (clk && !rst) {
        f0 = (uint16_t)USB_SERIAL_JTAG.fram_num.sof_frame_index;
        esp_rom_delay_us(3000);
        f1 = (uint16_t)USB_SERIAL_JTAG.fram_num.sof_frame_index;
        conf0 = USB_SERIAL_JTAG.conf0.val;
        raw = USB_SERIAL_JTAG.int_raw.val;
        bus_rst = (uint8_t)USB_SERIAL_JTAG.bus_reset_st.usb_bus_reset_st;
    }
    uint32_t now = now_ms();
    b[0] = 1;
    b[1] = s_usb_mode;
    b[2] = s_usb_lock_held;
    b[3] = on_usb();
    b[4] = (uint8_t)s_vbus_mv;
    b[5] = (uint8_t)(s_vbus_mv >> 8);
    memcpy(b + 6, &conf0, 4);
    b[10] = clk;
    b[11] = rst;
    memcpy(b + 12, &f0, 2);
    memcpy(b + 14, &f1, 2);
    b[16] = bus_rst;
    b[17] = clk && !rst ? usb_serial_jtag_is_connected() : 0;
    memcpy(b + 18, &raw, 4);
    b[22] = s_usbd_last[0];
    b[23] = s_usbd_last[1];
    uint32_t ago = s_usbd_last_at ? (now - s_usbd_last_at) / 1000 : 0xFFFF;
    uint16_t a16 = ago > 0xFFFF ? 0xFFFF : (uint16_t)ago;
    memcpy(b + 24, &a16, 2);
    b[26] = s_usb_on_bus != 0;
    b[27] = 0;
    uint32_t up = now / 1000;
    memcpy(b + 28, &up, 4);
    return 32;
}

static void handle_command(const uint8_t *d, int n, uint32_t now)
{
    uint16_t admin = tl_admin() ? tl_admin() : ADMIN_DIRECT;
    handle_op(d, n, now);
    if (n >= 6 && (d[0] == OP_SET_TIME || d[0] == OP_ADD_TIME) && d[1] < 2) {
        uint8_t b[7];
        b[0] = d[1];
        wr32le(b + 1, (uint32_t)s_val[d[1]]);
        wr16le(b + 5, admin);
        tl_put(EV_CLOCK, b, 7);
    }
    tl_watch(admin);
}

// A hello said "turn the mesh on" (mesh.c, from inside mesh_tick): power on (as Power on: refused on a low cell) and
// the mesh setting on, before mesh.c decides whether the link stays.
static void on_turn_on(void)
{
    uint32_t now = now_ms();
    if (s_pwr != PWR_ON) power_set(PWR_ON, now);
    if (s_cfg.no_mesh) {
        config_t c = s_cfg;
        c.no_mesh = 0;
        apply_config(&c, now);
    }
    mesh_setting_update();
}

// An event from another origin, just in from the network: into s_peers; an admin action for this button is
// carried out. In the origin's order, unless it was from before this button was here or comes too late (act_brief).
static bool act_brief(uint8_t op)
{
    switch (op) {
    case OP_POWER_OFF: case OP_FACTORY_OFF: case OP_MESH_OFF: case OP_REBOOT: case OP_FACTORY_RESET: case OP_LOG_ERASE:
    case OP_IDENTIFY: case OP_PLAY_SOUND: case OP_STOP_SOUND: case OP_SHOW_BATTERY:
        return true;
    default:
        return false;
    }
}
static void on_mesh_ev(uint16_t origin, int64_t t, uint8_t type, const uint8_t *pl, uint8_t n)
{
    take_jumps();
    peer_event(origin, t, type, pl, n);
    if (type != EV_ACTION || n < 4) return;
    uint16_t target = rd_u16(pl);
    uint8_t kind = pl[2];
    // Turning nodes on: recent ones make this node reach out to those that don't want links (mesh.c).
    if (kind == ACT_OP && (pl[3] == OP_POWER_ON || pl[3] == OP_MESH_ON || pl[3] == OP_POWER_OFF || pl[3] == OP_MESH_OFF))
        mesh_turn_on_event(target, t, pl[3] == OP_POWER_ON || pl[3] == OP_MESH_ON);
    if (target != mesh_id() && target != MESH_ALL) return;
    if (t < s_act_from) {
        ESP_LOGI(TAG, "action %04X (op %u) from before this button started: history, not carried out", origin, pl[3]);
        return;
    }
    int64_t late = mesh_net_ms64() - t;
    if (kind == ACT_OP && pl[3] == OP_IDENTIFY && target != MESH_ALL && late > IDENT_LATE_MS) {
        ESP_LOGI(TAG, "identify from %04X came %lld ms late: not done", origin, (long long)late);
        return;
    }
    if (late > (kind == ACT_OP && act_brief(pl[3]) ? ACT_BRIEF_MS : ACT_LATE_MS)) {
        ESP_LOGI(TAG, "action %04X (op %u) %lld s late: expired, not done", origin, pl[3], (long long)(late / 1000));
        return;
    }
    if (late > 2000) ESP_LOGI(TAG, "action %04X (op %u) %lld ms late", origin, pl[3], (long long)late);
    uint32_t now = now_ms();
    s_cmd_admin = origin;
    if (kind == ACT_CONFIG) {
        if (n - 3 == (int)sizeof(config_t) && pl[3] == CONFIG_VERSION) {
            config_t c;
            memcpy(&c, pl + 3, sizeof c);
            if (target == MESH_ALL) c.no_mesh = s_cfg.no_mesh;  // (Copy to all: each node keeps its own)
            if (s_pwr == PWR_AUTO) power_set(PWR_ON, now);
            apply_config(&c, now);
        } else {
            ESP_LOGW(TAG, "settings from %04X ignored (%d bytes, version %d)", origin, n - 3, pl[3]);
        }
    } else if (kind == ACT_OP) {
        handle_command(pl + 3, n - 3, now);
    }
    s_cmd_admin = 0;
    activity(now);
}

static void handle_op(const uint8_t *d, int n, uint32_t now)
{
    if (n < 1) return;
    activity(now);
    // Auto-off: any command (from the page or the network) is back on first, as if it had stayed on.
    if (s_pwr == PWR_AUTO) power_set(PWR_ON, now);
    // Off: things that need the displays, LEDs or speaker wake it briefly (peek).
    if (s_pwr == PWR_OFF && (d[0] == OP_IDENTIFY || d[0] == OP_SHOW_BATTERY || d[0] == OP_PLAY_SOUND))
        power_set(PWR_PEEK, now);
    switch (d[0]) {
    case OP_POWER_ON:
        s_factory_off_at = 0;  // (a Shipping just before it, both come late together: this one is what's wanted)
        power_set(PWR_ON, now);
        break;
    case OP_MESH_ON:
    case OP_MESH_OFF:
        if (s_pwr != PWR_ON && d[0] == OP_MESH_ON) power_set(PWR_ON, now);  // (the mesh is only while on)
        if (s_cfg.no_mesh != (d[0] == OP_MESH_OFF)) {
            config_t c = s_cfg;
            c.no_mesh = d[0] == OP_MESH_OFF;
            apply_config(&c, now);
        }
        mesh_setting_update();
        break;
    case OP_START:
        s_game_paused = false;
        if (s_winner < 0 && !s_running) {
            s_running = true;
            s_fresh = false;
            AUDIO_PLAY(SLOT_EVENT, SND_START);
        }
        break;
    case OP_PAUSE:
        if (s_running) {
            s_running = false;
            AUDIO_PLAY(SLOT_EVENT, SND_PAUSE);
        }
        break;
    case OP_RESET:
        game_reset(now);
        AUDIO_PLAY(SLOT_EVENT, SND_RESET);
        break;
    case OP_IDENTIFY: {
        uint32_t ms = n >= 3 ? (uint32_t)(d[1] | d[2] << 8) : 0;
        if (!ms) ms = IDENT_MS;
        if (ms > 10000) ms = 10000;
        // With a start time (identify all): at that network time, so every button flashes and beeps together
        // (the beeps to the sample), and how together shows how well the network clocks agree. Late (it
        // arrived after it): at once.
        int32_t wait = 0;
        int64_t at = n >= 7 ? net_start_us(rd_u32(d + 3), &wait) : 0;
        if (at) {
            s_ident_at = now + (uint32_t)wait;
            s_ident_len = ms;
        } else {
            identify_start(now, ms);
        }
        audio_start_at(at);
        identify_sound(ms);
        audio_start_at(0);
        break;
    }
    case OP_SET_TIME:
    case OP_ADD_TIME:
        if (n >= 6 && d[1] < 2) {
            int32_t v = rd_i32(d + 2);
            s_val[d[1]] = d[0] == OP_SET_TIME ? v : s_val[d[1]] + v;
            clock_changed();
            share_clock(d[1]);
        }
        break;
    case OP_SET_OWNER:
        if (n >= 2) {
            int o = (int8_t)d[1];
            if (o < -1 || o > 1) break;
            if (o != s_owner) {  // set by an admin: no retake or advance count from it (see line_join)
                s_owned_last = o;
                s_owned_since = 0;
            }
            s_owner = o;
            s_fresh = false;
            if (o >= 0 && game_mode() == MODE_TEAMS && s_winner < 0) {
                if (s_game_paused) s_game_was_running = true;  // goes live at the game resume
                else s_running = true;
            }
            if (o >= 0) play_team(o);
            ESP_LOGI(TAG, "owner set to %d from the page", o + 1);
        }
        break;
    case OP_PLAY_SOUND:
        // With a start time (play all): at that network time, to the sample, as identify all. Late (it
        // arrived after it): at once. There's no deadline: it always plays.
        if (n >= 2) {
            int32_t wait;
            audio_start_at(n >= 6 ? net_start_us(rd_u32(d + 2), &wait) : 0);
            play_sound_id(d[1]);
            audio_start_at(0);
        }
        break;
    case OP_STOP_SOUND:
        stop_event();
        audio_pcm_stop();
        break;
    case OP_GAME_PAUSE:
        if (!s_game_paused) {
            s_game_paused = true;
            s_game_was_running = s_running;
            if (s_running) {
                s_running = false;
                AUDIO_PLAY(SLOT_EVENT, SND_PAUSE);
            }
            ESP_LOGI(TAG, "GAME PAUSE (was %s)", s_game_was_running ? "running" : "stopped");
        }
        break;
    case OP_GAME_RESUME:
        if (s_game_paused) {
            s_game_paused = false;
            if (s_game_was_running && s_winner < 0 && !s_running) {
                s_running = true;
                AUDIO_PLAY(SLOT_EVENT, SND_START);
            }
            ESP_LOGI(TAG, "GAME RESUME");
        }
        break;
    case OP_REBOOT:
        // A moment first, so the network passes the action on (and the write response goes out).
        ESP_LOGW(TAG, "reboot requested from the page");
        s_reboot_at = (now + 1000 + USB_REPLUG_MS + 500) | 1;
        s_usb_detach_at = (now + 1000) | 1;  // (usb_replug)
        if (s_reboot_lock) esp_pm_lock_acquire(s_reboot_lock);
        break;
    case OP_SHOW_BATTERY:
        s_batt_until = now + BATT_SHOW_MS;
        AUDIO_PLAY(SLOT_EVENT, SND_BATT);
        break;
    case OP_FACTORY_RESET:
        factory_reset(now);
        break;
    case OP_POWER_OFF:
        switch_off(now);
        intent_set(INTENT_OFF);  // (also out of shipping, from a shipping peek)
        break;
    case OP_SET_PLACE:
        if (n >= 11 && d[1] <= PLACE_MOBILE) {
            s_place.mode = d[1];
            s_place.flags = d[2] & (PLACE_HAS_POS | PLACE_XY);
            if (!(s_place.flags & PLACE_XY)) s_place.flags = 0;  // (a latitude and longitude, from an older page: not kept)
            s_place.x = s_place.flags ? (int32_t)rd_u32(d + 3) : 0;
            s_place.y = s_place.flags ? (int32_t)rd_u32(d + 7) : 0;
            config_blob_save("place", &s_place, sizeof s_place);
            ble_set_mobile(s_place.mode == PLACE_MOBILE);
            tl_place();
            tl_status(false);  // (mobile or not: its ranging bits)
        }
        break;
    case OP_FTM_OFFSET:
        if (n >= 3) {
            config_t c = s_cfg;
            c.ftm_offset_cm = (int16_t)(d[1] | d[2] << 8);
            ESP_LOGI(TAG, "FTM offset %d cm", c.ftm_offset_cm);
            apply_config(&c, now);
        }
        break;
    case OP_LOG_ERASE:
        slog_erase();
        break;
    case OP_USB_DEBUG:
        if (n >= 2) usb_debug(d + 1, n - 1, now);
        break;
    case OP_RANGE_AT:
        break;  // (no longer used: ranging runs in slots all the time, ftm.c)
    case OP_SET_LINE:
        // A line as the page has it: those listed in order; a button that's in it and not listed leaves.
        if (n >= 10) {
            line_t l = {0};
            l.id = rd_u16(d + 1);
            l.type = d[3];
            l.ends = d[4];
            l.retake_s = rd_u16(d + 5);
            l.advance_s = rd_u16(d + 7);
            int m = d[9], owner = -1;
            if (m > LINE_MEMBERS) m = LINE_MEMBERS;
            if (10 + 3 * m > n || (l.type & 15) > LINE_FORGE || l.type >> 4 > LINE_PDX_ALLOW) break;
            for (int k = 0; k < m; k++) {
                l.members[k] = rd_u16(d + 10 + 3 * k);
                if (l.members[k] == mesh_id()) owner = (int8_t)d[12 + 3 * k];  // -1 as is, 0 / 1 a team, 2 uncaptured
            }
            l.n = (uint8_t)m;
            if (owner > 2 || owner < -1) owner = -1;
            s_form.on = false;  // (an admin's line replaces any forming, and any confirm still on its way)
            s_line_admin_t = mesh_net_ms64();
            if (!l.id || !line_join(&l, owner, now)) {
                if (in_line() && (!l.id || s_line.id == l.id)) line_leave(now);
            }
        }
        break;
    case OP_RESTORE:
        // A rewind from the page: this button's game state as it was at an earlier moment, into a game pause
        // (the page pauses everything first), so a game resume carries on from there on every button at once.
        if (n >= 16) {
            int o = (int8_t)d[1], w = (int8_t)d[2];
            if (o < -1 || o > 1 || w < -1 || w > 1) break;
            uint32_t ago = rd_u32(d + 12);
            if (w < 0 && s_winner >= 0) {
                s_win_alarm_until = now;
                stop_event();
            }
            s_owner = o;
            s_winner = w;
            s_val[0] = rd_i32(d + 4);
            s_val[1] = rd_i32(d + 8);
            s_game_paused = true;
            s_game_was_running = (d[3] & 1) && w < 0;
            s_running = false;
            s_fresh = false;
            s_owned_last = s_owner;  // (so the main loop doesn't take this as a new capture)
            s_owned_since = ago == 0xFFFFFFFFu ? 0 : (now - ago) | 1;
            s_line_seen[0] = s_line_seen[1] = -1;
            tl_snapshot(SNAP_REWIND);
            ESP_LOGI(TAG, "REWOUND: owner %d, winner %d, clocks %ld/%ld ms, %s at the resume", o + 1, w + 1, (long)s_val[0],
                     (long)s_val[1], s_game_was_running ? "runs" : "stays stopped");
        }
        break;
    case OP_FACTORY_OFF:
        if (!BOARD_CAN_WAKE_DEEP) {
            // Shipping's deep sleep wakes on a lid press or USB appearing: this board has neither, and every
            // start after it would go straight back (only a new firmware would bring it out). So off instead,
            // still in the network, as a button with a good battery is (a stopgap: design/plans.md).
            ESP_LOGW(TAG, "factory off requested: off instead (this board has nothing that wakes it from deep sleep)");
            switch_off(now);
            intent_set(INTENT_OFF);
            break;
        }
        // A moment first, so the network passes the command on (and hears this button's last state).
        s_factory_off_at = now + 1500;
        if (!s_factory_off_at) s_factory_off_at = 1;
        ESP_LOGW(TAG, "factory off requested");
        break;
    default:
        ESP_LOGW(TAG, "unknown command %d", d[0]);
    }
}

static void ble_service(uint32_t now)
{
    ble_msg_t m;
    while (ble_poll(&m)) {
        if (m.kind == BLE_MSG_CONFIG) {
            if (m.len == sizeof(config_t) && m.data[0] == CONFIG_VERSION) {
                config_t c;
                memcpy(&c, m.data, sizeof c);
                if (s_pwr == PWR_AUTO) power_set(PWR_ON, now);
                apply_config(&c, now);
            } else {
                ESP_LOGW(TAG, "config write ignored (%d bytes, version %d)", m.len, m.data[0]);
            }
        } else if (m.data[0] == OP_LOADER) {
            // (here, not in handle_command: an admin action for every button would leave the game without any)
            if (m.len != 5 || memcmp(m.data + 1, "LOAD", 4)) continue;
            if (batt_level() >= BATT_DEAD || (batt_level() == BATT_LOW && !on_usb())) {
                ESP_LOGW(TAG, "update loader: not on a low battery (%d mV)", s_batt_mv);
                continue;
            }
            ESP_LOGW(TAG, "update loader requested from the page");
            s_loader_at = (now + 500) | 1;  // (a moment first, so the write's response goes out)
        } else {
            handle_command(m.data, m.len, now);
        }
        activity(now);
    }
}

// Brightness from the setting (the page's slider, 0..255) and idle dimming.
// LEDs: logarithmic, 2 % at the bottom of the slider (never fully off) to 100 % at the top, since
// the eye sees ratios. Dimmed means "at most 10 %".
// Displays (GN1650, steps 1..8): 1/8 at the bottom, full from 30 % of the slider up, so they keep
// up with the LEDs, which outshine them at the same setting.
#define LED_MIN_FRAC 0.02f
// Caps in setting units. LED settings go through led_curve: 210 = 50 % duty, 177 = 30 %. Volume
// settings are dB (100 = 0 dB, 0.4 dB a step): 85 = -6 dB (half amplitude), 74 = -10.4 dB (30 %).
#define BROWNOUT_CAP_LED 210
#define BROWNOUT_CAP_VOL 85
#define BOOT_CAP_LED     177
#define BOOT_CAP_VOL     74
#define USB_FULL_CAP_VOL 80   // -8 dB: on USB with the battery reading over 90 % (see usb_maybe_no_cell)
static int led_curve(int setting)
{
    int v = (int)(255.0f * LED_MIN_FRAC * powf(1.0f / LED_MIN_FRAC, setting / 255.0f) + 0.5f);
    return v < 1 ? 1 : v > 255 ? 255 : v;
}
// The LED setting in use: while BOOT is held, at most BOOT_CAP_LED. A brown-out with BOOT down restarts
// into the ROM loader (IO9 is a strapping pin), which only a power cycle leaves, so a hold mustn't sag VSYS.
static int led_setting(void)
{
    int v = s_cfg.led_level;
    return s_in[IN_BOOT].state && v > BOOT_CAP_LED ? BOOT_CAP_LED : v;
}
// On USB with the estimate above 90 % (or none yet), there may be no cell: VSYS is then the charger's
// output, which collapses under a loud sound fast enough to drop the chip to a power-on reset, past the
// brown-out detector (so the brown-out cap never runs). There's no way to see the cell directly, but
// with no cell the estimate always reads full, so below 90 % (or off USB) there is a cell and the
// setting applies as it is.
// Once a cell has been seen like that, it's assumed to stay until the next power-on or brown-out reset
// (either could mean it ran without one), so a full cell on charge isn't capped like a missing one. After
// one, it goes by the readings again until it sees a cell again. Kept in RTC RAM: through deep sleep and
// every other reset.
enum { CELL_UNKNOWN, CELL_SEEN };
static RTC_NOINIT_ATTR uint32_t s_cell, s_cell_check;
#define CELL_CHECK 0xCE11C0DEu
static uint32_t cell_state(void) { return s_cell_check == (s_cell ^ CELL_CHECK) ? s_cell : CELL_UNKNOWN; }
static void cell_set(uint32_t v)
{
    s_cell = v;
    s_cell_check = v ^ CELL_CHECK;
}
static bool usb_maybe_no_cell(void)
{
    bool maybe = on_usb() && (!s_batt_mv || batt_percent(s_batt_mv) > 90);
    if (!maybe && cell_state() == CELL_UNKNOWN) {
        cell_set(CELL_SEEN);
        ESP_LOGI(TAG, "a cell is there (%s): no USB-full volume cap until a power-on or brown-out reset",
                 on_usb() ? "the estimate is 90 % or under" : "running off USB");
    }
    return maybe && cell_state() != CELL_SEEN;
}
static void volume_apply(void)
{
    static int applied = -1;
    int v = s_cfg.volume;
    if (s_in[IN_BOOT].state && v > BOOT_CAP_VOL) v = BOOT_CAP_VOL;
    if (usb_maybe_no_cell() && v > USB_FULL_CAP_VOL) v = USB_FULL_CAP_VOL;
    if (v == applied) return;
    if (applied >= 0) ESP_LOGI(TAG, "volume %d (setting %d)", v, s_cfg.volume);
    applied = v;
    diag_ev(DEV_VOL, 0, (uint16_t)v);
    audio_set_volume(v);
}
static int led_level(void)
{
    int v = led_curve(led_setting());
    return s_dim && s_pwr != PWR_AUTO && v > DIM_LEVEL ? DIM_LEVEL : v;
}
static int disp_max(void)
{
    int m = 1 + (led_setting() * 7 + 38) / 77;  // 77 = 30 % of 255
    if (m > DISP_FULL) m = DISP_FULL;
    return s_dim && s_pwr != PWR_AUTO && m > 2 ? 2 : m;
}
static int disp_level(int bright)
{
    if (bright <= 0) return 0;
    int b = (bright * disp_max() + DISP_FULL - 1) / DISP_FULL;
    if (b < 1) b = 1;
    // 1/8 is the GN1650's lowest step: keep highlighted displays one step above
    // dim ones so the difference survives a low brightness setting.
    if (bright > DISP_DIM && b < 2) b = 2;
    return b;
}

// ---------------------------------------------------------------- rendering
static bool capture_dark(void);
static bool batt_showing(uint32_t now) { return (int32_t)(s_batt_until - now) > 0; }
static bool identifying(uint32_t now) { return (int32_t)(s_ident_until - now) > 0; }
// Identify's flash: lit for 125 ms, dark for 125 ms, counted from its start.
static bool ident_lit(uint32_t now) { return !(((now - s_ident_from) / 125) & 1); }
// ms to the next flash edge (or the waiting start), for the loop's wait; -1 if none.
static int32_t ident_next_ms(uint32_t now)
{
    if (s_ident_len) return (int32_t)(s_ident_at - now);
    if (!identifying(now)) return -1;
    return 125 - (int32_t)((now - s_ident_from) % 125);
}

static void render_clock(uint8_t seg[4], int32_t ms, bool round_up)
{
    int s = round_up ? (ms + 999) / 1000 : ms / 1000;
    if (s > 99 * 60 + 59) {
        // Over 99:59, hours and minutes: "9h:59" while it fits, then "12:34" (99:59 at most).
        // (Counting down, the minute shown is the one under way, as the seconds are below this.)
        int m = round_up ? (s + 59) / 60 : s / 60;
        if (m > 99 * 60 + 59) m = 99 * 60 + 59;
        int h = m / 60;
        m %= 60;
        seg[0] = display_digit(h < 10 ? h : h / 10);
        seg[1] = h < 10 ? display_char('h') : display_digit(h % 10);
        seg[2] = display_digit(m / 10);
        seg[3] = display_digit(m % 10);
        return;
    }
    int m = s / 60;
    s %= 60;
    seg[0] = m >= 10 ? display_digit(m / 10) : 0;
    seg[1] = display_digit(m % 10);
    seg[2] = display_digit(s / 10);
    seg[3] = display_digit(s % 10);
}

// A won game in auto-off's flash: the ring blinks on-off-on-off-on (from the moment it lights, after
// the rails' 30 ms), so it reads as "already won" from a distance; the displays stay lit throughout.
static bool auto_won_ring_on(uint32_t now)
{
    int32_t left = (int32_t)(s_flash_until - now);
    int32_t in = AUTO_FLASH_MS - left;
    if (in < 0) in = 0;
    return ((in / AUTO_WON_BLINK_MS) & 1) == 0;
}

// One timer, uncaptured: the clock on one display only (the team the next press goes for, else the
// first), so it reads as one clock from the start, not two.
static int one_timer_side(void)
{
    int c = capture_target();
    return c >= 0 ? c : 0;
}
// A line's own display for team t's side, or false for the normal teams-only one.
static bool line_display(int t, uint8_t seg[4], int *bright)
{
    uint32_t now = now_ms();
    line_rule_t r0 = line_rule(0, now), r1 = line_rule(1, now), r = t == 0 ? r0 : r1;
    if (!r0.enabled && !r1.enabled) {
        for (int i = 0; i < 4; i++) seg[i] = display_char('-');
        display_colon(seg, true);
        *bright = DISP_DIM;
        return true;
    }
    if (r.enabled && r.wait_ms > 0) {
        render_clock(seg, r.wait_ms, true);
        display_colon(seg, true);
        *bright = DISP_FULL;
        return true;
    }
    return false;
}
// ---- distance mode (MODE_DISTANCE): the game is teams-only; each display shows this node's own FTM distance to a
// node beside it, from its latest session to it: in a line, the previous (DISP1) and next (DISP2) members, wrapping
// at the ends; otherwise the nearest (DISP1) and second nearest (DISP2) of those with a valid distance. The team LED
// next to each display shows how many of that session's 8 readings were valid (DIST_COLOUR). The displays go dark for
// DIST_BLANK_MS after each ranging window ends, to show when they happen.
#define DIST_STALE_MS 30000  // a session older than this is no distance (about 3 slots: a node gone, or not ranging)
#define DIST_BLANK_MS 80
// By valid readings, 0..8: off, red, orange, yellow, green, cyan, blue, violet, white (LED values, after gamma).
static const rgb_t DIST_COLOUR[9] = {{0, 0, 0},     {255, 0, 0},   {255, 40, 0},  {255, 130, 0}, {0, 255, 0},
                                     {0, 200, 255}, {0, 0, 255},   {180, 0, 255}, {255, 255, 255}};
typedef struct {
    bool ok;        // a distance
    int32_t cm;     // less both offsets (this node's and the other's), at least 0
    uint8_t valid;  // of 8 (0: failed, or nothing)
} dist_t;
static dist_t dist_of(const ftm_own_t *o, uint32_t now)
{
    dist_t d = {0};
    if (!o || now - o->at > DIST_STALE_MS) return d;
    d.valid = o->valid > 8 ? 8 : o->valid;
    if (o->cm == 0xFFFF) return d;
    d.ok = true;
    d.cm = (int32_t)o->cm - s_cfg.ftm_offset_cm - o->off_cm;
    if (d.cm < 0) d.cm = 0;
    return d;
}
static void distances(dist_t out[2], uint32_t now)
{
    ftm_own_t own[32];
    int n = ftm_own(own, 32);
    out[0] = out[1] = (dist_t){0};
    if (in_line()) {
        if (s_line.n < 2) return;
        int i = s_line.index - 1;
        uint16_t nb[2] = {s_line.members[(i + s_line.n - 1) % s_line.n], s_line.members[(i + 1) % s_line.n]};
        for (int t = 0; t < 2; t++)
            for (int k = 0; k < n; k++)
                if (own[k].id == nb[t]) out[t] = dist_of(&own[k], now);
        return;
    }
    for (int k = 0; k < n; k++) {
        dist_t d = dist_of(&own[k], now);
        if (!d.ok) continue;
        if (!out[0].ok || d.cm < out[0].cm) out[1] = out[0], out[0] = d;
        else if (!out[1].ok || d.cm < out[1].cm) out[1] = d;
    }
}
// "12:34" 12.34 m; "1234" 1234 m from 100 m; "--:--" none.
static void render_distance(uint8_t seg[4], const dist_t *d)
{
    if (!d->ok) {
        for (int i = 0; i < 4; i++) seg[i] = display_char('-');
        display_colon(seg, true);
    } else if (d->cm < 10000) {
        int v = (int)d->cm;
        seg[0] = v >= 1000 ? display_digit(v / 1000) : 0;
        seg[1] = display_digit(v / 100 % 10);
        seg[2] = display_digit(v / 10 % 10);
        seg[3] = display_digit(v % 10);
        display_colon(seg, true);
    } else {
        int m = (int)((d->cm + 50) / 100);
        display_number(seg, m > 9999 ? 9999 : m);
    }
}
static bool dist_blank(uint32_t now)
{
    uint32_t e = ftm_window_ended();
    return distance_mode() && s_pwr == PWR_ON && e && now - e < DIST_BLANK_MS;
}

static void render_displays(uint32_t now)
{
    dist_t dist[2];
    if (distance_mode()) distances(dist, now);
    uint8_t segs[2][4] = {{0}};
    int brights[2];
    for (int t = 0; t < 2; t++) {
        uint8_t *seg = segs[t];
        int bright = 0;
        bool lid_off = s_pwr == PWR_ON && s_face.state && s_hold_stage == HS_RESET &&
                       input_held_ms(&s_face) >= hold_off_warn_ms();
        if (s_boot_off_showing || lid_off) {
            display_text(seg, t == 0 ? "HoLd" : " oFF");
            bright = DISP_FULL;
        } else if (identifying(now)) {
            memset(seg, 0xFF, sizeof segs[t]);
            bright = ident_lit(now) ? DISP_FULL : 0;
        } else if (s_ask.on && s_pwr == PWR_PEEK) {
            char b[5] = "    ";
            b[3] = (char)('0' + ASK_TAPS - s_ask.taps);
            bool go = !s_ask.went || (!s_ask.taps && now - s_ask.from < ASK_GO_MIN_MS);
            display_text(seg, go ? (t == 0 ? " LEt" : " gO ") : t == 0 ? " tAP" : b);
            bright = DISP_FULL;
        } else if (batt_showing(now)) {
            if (t == 0) {
                display_text(seg, "bAtt");
            } else {
                int pct = batt_percent(batt_now_mv());
                if (pct < -999) pct = -999;
                if (pct > 9999) pct = 9999;
                display_number(seg, pct < 0 ? -pct : pct);
                if (pct < 0) {  // minus sign just left of the digits
                    int first = 0;
                    while (first < 3 && seg[first] == 0) first++;
                    if (first > 0) seg[first - 1] = display_char('-');
                }
            }
            bright = DISP_FULL;
        } else if (line_showing(now)) {
            if (t == 0) {
                display_text(seg, "LinE");
            } else if (in_line()) {
                char b[8];
                snprintf(b, sizeof b, "%c%3d", line_letter(s_line.id), s_line.index % 100);
                display_text(seg, b);
            } else {
                display_text(seg, "  --");
            }
            bright = DISP_FULL;
        } else if (need_showing(now)) {
            if (t == 0) display_text(seg, "nEEd");
            else if (s_need >= 1) display_number(seg, s_need);
            else display_text(seg, "  --");
            bright = DISP_FULL;
        } else if (distance_mode()) {
            // Distance: on both, lit as teams only's (the owner, or the team a hold goes to; uncaptured, neither);
            // the colon is the decimal point, so it doesn't blink.
            bool holding = s_face.state && s_hold_stage == HS_BUILD && !s_hold_gp && !s_denied;
            render_distance(seg, &dist[t]);
            bright = holding ? (t == s_hold_target ? DISP_FULL : DISP_DIM)
                   : s_owner >= 0 ? (t == s_owner ? DISP_FULL : DISP_DIM)
                                  : DISP_IDLE;
            if (dist_blank(now)) bright = 0;
        } else if (in_line() && s_winner < 0 && !(s_face.state && s_hold_stage == HS_BUILD && !s_denied && !s_hold_gp) &&
                   line_display(t, seg, &bright)) {
            // (a line: "--:--" on both while nobody can take it; the time until a team can, on its display,
            // while that counts down; otherwise it's a teams-only button, below)
        } else if (game_mode() == MODE_TEAMS || s_cfg.show_numbers) {
            // Two timers: both clocks, always. One timer (the shared clock) and teams only
            // (dashes, as a place for the colon and highlight): only on the owner's display,
            // the other stays blank, so it reads as one thing that belongs to the owner.
            // Uncaptured, it's on both and nobody is lit (one timer: on one_timer_side's only); a hold towards a capture also
            // lights the team it goes to.
            const int src = t;
            // Held towards a capture: the old state is gone at once. The new team is
            // lit; the old owner's clock keeps ticking (dim) until the capture.
            bool holding = s_face.state && s_hold_stage == HS_BUILD && s_winner < 0 && !s_hold_gp && !s_denied;
            bool shown = game_mode() == MODE_TWO_TIMERS ||
                         (s_winner >= 0 ? src == s_winner
                                        : (s_owner < 0 && (game_mode() != MODE_ONE_TIMER || src == one_timer_side())) ||
                                              src == s_owner || (holding && src == s_hold_target));
            if (shown) {
                if (game_mode() == MODE_TEAMS) {
                    for (int i = 0; i < 4; i++) seg[i] = display_char('-');
                } else {
                    render_clock(seg, s_val[src], !s_cfg.count_up);
                }
                bool colon = true;
                if (s_winner >= 0) {
                    bool lit = s_pwr == PWR_AUTO || ((now / 250) & 1);  // (auto-off's flash: lit throughout)
                    bright = src == s_winner ? (lit ? DISP_FULL : 0) : DISP_DIM;
                } else if (holding) {
                    bright = src == s_hold_target ? DISP_FULL : DISP_DIM;
                    if (s_running && src == s_owner) colon = (now % 250) >= 125;
                } else if (s_running && s_owner >= 0) {
                    if (src == s_owner) {
                        colon = (now % 250) >= 125;  // 4 Hz, so the owner is obvious at a glance
                        bright = DISP_FULL;
                    } else {
                        bright = DISP_DIM;
                    }
                } else if (s_owner >= 0) {
                    bright = src == s_owner ? DISP_FULL : DISP_DIM;  // paused: the owner is lit
                } else {
                    bright = DISP_IDLE;  // uncaptured: nobody is lit
                }
                display_colon(seg, colon);
                if (!holding && s_winner < 0 && !s_running && s_owner == src) {
                    // Paused: a single slow-blinking dot instead of the colon.
                    seg[2] &= (uint8_t)~SEG_COLON;
                    seg[3] = (uint8_t)((seg[3] & ~SEG_COLON) | (((now / 1000) & 1) ? SEG_COLON : 0));
                } else if (!holding && s_winner < 0 && s_owner < 0 && capture_target() == src) {
                    // Uncaptured: one colon dot missing on the team the next press goes
                    // for. Subtle on purpose: it must never look claimed.
                    seg[2] &= (uint8_t)~SEG_COLON;
                }
            }
        }
        if (capture_dark()) memset(seg, 0, sizeof segs[t]);
        brights[t] = bright;
    }
    // While the lid is pressed, the brighter of the two (the team it's for) is at full, whatever the setting.
    bool press = s_face.state && s_pwr == PWR_ON && !identifying(now) && brights[0] != brights[1];
    for (int t = 0; t < 2; t++) {
        int b = brights[t];
        display_set(t, segs[t], identifying(now) || (press && b > brights[1 - t]) ? b : disp_level(b));
    }
}

// Hold fills: the first LED is lit from the start, and the other five come on one after another, each
// at the end of its fifth of the hold, so the 6th reaches full at the end. Each one waits at `dim`
// (0 = off), then rises in a short smooth fade (FILL_RAMP_MS, or the whole fifth if that's shorter),
// even to the eye: a clear step around the ring, not a slow creep. Levels are 0..255 of the overall
// brightness.
//   The capture fill keeps its unfilled LEDs dim, so the whole ring shows the team. Dim is the lowest
//   brightness the setting allows (FILL_DIM_ABS, the same 2 % duty, which still holds the colour), and
//   while a capture builds the overall brightness is at least HOLD_MIN_LEVEL, 8 times that, so lit and
//   unlit are clearly apart even at the lowest setting (they look about 3 times apart). It goes back
//   to the setting as soon as it's captured.
#define FILL_RAMP_MS    200
#define FILL_DIM_ABS    5    // 2 % duty: led_curve(0)
#define HOLD_MIN_LEVEL  40   // 16 % duty
static void ring_fill(rgb_t ring[6], rgb_t c, int level, uint32_t done, uint32_t span, int dim)
{
    float slot = span / 5.0f, ramp = slot < FILL_RAMP_MS ? slot : FILL_RAMP_MS;
    float d = dim > 0 ? powf(dim / (float)level, 1.0f / 2.2f) : 0.0f;  // dim, in perceived terms
    for (int i = 0; i < 6; i++) {
        float t = i == 0 ? 1.0f : ((float)done - (slot * i - ramp)) / ramp;
        t = t < 0 ? 0 : t > 1 ? 1 : t;
        int v = (int)(level * powf(d + (1.0f - d) * t, 2.2f) + 0.5f);
        ring[i] = v > 0 ? rgb_scale(c, v) : (rgb_t){0};
    }
}
// The capture fill is showing (a press building to a capture): it gets the brightness floor.
static bool capture_building(void)
{
    return s_face.state && s_pwr == PWR_ON && s_hold_stage == HS_BUILD && s_winner < 0 && !s_hold_gp && !s_denied;
}
// The moment of a capture: everything dark for CAPTURE_DARK_MS (then the new owner, as normal, while
// the call plays; then the count towards the pause).
static bool capture_dark(void)
{
    return s_face.state && s_pwr == PWR_ON && s_hold_stage == HS_CAPTURED && s_hold_shift &&
           input_held_ms(&s_face) - hold_capture_ms() < CAPTURE_DARK_MS;
}
static int capture_level(void)
{
    int l = led_level();
    return l < HOLD_MIN_LEVEL ? HOLD_MIN_LEVEL : l;
}

// The ring beside the centre LEDs at full (four taps, in a line): half way by eye from the brightness setting to a
// hold's least, so about as bright as a hold's ring LED part way through coming on. From that least up, as it is.
static int beside_line_level(int level)
{
    if (level >= HOLD_MIN_LEVEL) return level;
    return (int)(powf((powf(level, 1.0f / 2.2f) + powf(HOLD_MIN_LEVEL, 1.0f / 2.2f)) / 2.0f, 2.2f) + 0.5f);
}

static void render_leds(uint32_t now)
{
    rgb_t frame[LED_COUNT] = {0};
    rgb_t ring[6] = {0};  // clockwise from north
    bool ring_line = false, centre_line = false;  // in a line's colours: full brightness, whatever the setting

    // The team LEDs: medium, but while a capture builds as faint as the ring's unlit LEDs, so the team it's for is the
    // only colour that stands out. (Relative to the overall level then, capture_level, as the ring's.)
    const bool building = capture_building();
    const int faint = (FILL_DIM_ABS * 255 + capture_level() / 2) / capture_level();
    int centre = building ? faint : CENTRE_LEVEL;
    // In a line, its colours in place of the teams', so which line it's in can always be seen.
    frame[LED_IDX_TEAM1] = rgb_scale(in_line() ? line_colour(s_line.id, 0) : team_colour(0), centre);
    frame[LED_IDX_TEAM2] = rgb_scale(in_line() ? line_colour(s_line.id, 1) : team_colour(1), centre);
    if (distance_mode()) {  // (each by its display: how many of the readings it shows were valid)
        dist_t d[2];
        distances(d, now);
        frame[LED_IDX_TEAM1] = rgb_scale(DIST_COLOUR[d[0].valid], centre);
        frame[LED_IDX_TEAM2] = rgb_scale(DIST_COLOUR[d[1].valid], centre);
    }

    // Base: owner colour. Not held, the button shows only what's true: a hold let go early snaps straight back to the
    // owner, with no fading or half-filled ring, so nobody runs off thinking they captured it.
    if (s_winner >= 0) {
        if (s_pwr == PWR_AUTO ? auto_won_ring_on(now) : (now / 250) & 1)
            for (int i = 0; i < 6; i++) ring[i] = rgb_scale(team_colour(s_winner), RING_LEVEL);
    } else if (s_owner >= 0 && s_running) {
        for (int i = 0; i < 6; i++) ring[i] = rgb_scale(team_colour(s_owner), RING_LEVEL);
    } else if (s_owner >= 0) {
        // Paused with an owner: faint slow blink, only noticeable up close.
        if (((now / 500) & 1) || s_pwr == PWR_AUTO)  // (auto-off's flash: lit throughout)
            for (int i = 0; i < 6; i++) ring[i] = rgb_scale(team_colour(s_owner), PAUSED_LEVEL);
    } else {
        // Uncaptured: slow (0.5 Hz) faint pale green pulse. No team colour, so it can
        // never be mistaken for claimed.
        float ph = (float)(now % 2000) / 2000.0f;
        int level = s_pwr == PWR_AUTO ? UNCAPTURED_LEVEL : (int)(UNCAPTURED_LEVEL * 0.5f * (1.0f - cosf(2.0f * (float)M_PI * ph)) + 0.5f);
        for (int i = 0; i < 6; i++) ring[i] = rgb_scale(UNCAPTURED_COLOUR, level);
    }

    // Hold progress.
    if (s_face.state) {
        uint32_t held = input_held_ms(&s_face);
        uint32_t h1 = hold_capture_ms(), h2 = hold_pause_ms(), h3 = hold_reset_ms();
        // (The fills other than the capture keep their unfilled LEDs off: they're not for players.)
        if (s_winner >= 0 && s_hold_stage < HS_RESET) {
            ring_fill(ring, RED, 160, held, h3, 0);
        } else if (s_hold_gp && s_hold_stage <= HS_CAPTURED) {
            // Game paused: a slow white fill towards the release, never a team colour.
            ring_fill(ring, WHITE, 70, held, h2, 0);
        } else if (s_hold_stage == HS_BUILD && s_denied) {
            // (a line said no: the ring stays as it is)
        } else if (s_hold_stage == HS_BUILD) {
            rgb_t c = s_hold_target >= 0 ? team_colour(s_hold_target) : WHITE;
            ring_fill(ring, c, 255, s_hold_slow ? (uint32_t)s_hold_prog : held, h1, faint);
        } else if (s_hold_stage == HS_CAPTURED) {
            uint32_t c0 = hold_count_ms();  // (until then the call plays over the normal display)
            if (held >= c0) ring_fill(ring, WHITE, 70, held - c0, h2 - c0, 0);
        } else if (s_hold_stage == HS_PAUSED) {
            ring_fill(ring, RED, 160, held - h2, h3 - h2, 0);
        } else if (held >= hold_off_warn_ms()) {
            // Past the reset, still held: the ring drains towards the power-off.
            uint32_t w = hold_off_warn_ms(), span = hold_off_ms() - w;
            int n = 6 - (int)((held - w) * 6 / span);
            for (int i = 0; i < 6; i++) ring[i] = (i < n) ? rgb_scale(WHITE, 120) : (rgb_t){0};
        } else {
            for (int i = 0; i < 6; i++) ring[i] = rgb_scale(WHITE, 120);
        }
    }

    // Holding together with other buttons (towards forming a line): all flash one line's colours on a shared beat.
    if (s_face.state && s_hold_stage >= HS_PAUSED && s_hold_stage <= HS_RESET && s_radio) {
        uint16_t ids[PEERS_MAX];
        int n = form_group(ids, true);
        if (n >= 2) {
            uint16_t id = line_id_of(ids, n);
            bool on = !((net_now() / 250) & 1);
            for (int i = 0; i < 6; i++) ring[i] = on ? line_colour(id, ring_half(i)) : (rgb_t){0};
            ring_line = true;
        }
    }
    if ((int32_t)(s_denied_flash_until - now) > 0)
        for (int i = 0; i < 6; i++) ring[i] = rgb_scale(RED, 120);
    // "LinE": the line's colours on the two centre LEDs. On joining, also a sweep down the line on the ring, each
    // button lit in turn (checks the order at a glance); from four taps, the ring stays as it is, a bit brighter so it
    // can still be seen beside the centre at full (beside_line_level).
    bool ring_beside = false;
    if (line_showing(now) && in_line() && !building) {
        bool sweep = line_joining(now);
        bool lit = (net_now() / 150) % s_line.n == (uint32_t)(s_line.index - 1);
        for (int i = 0; i < 6 && sweep; i++) ring[i] = rgb_scale(line_colour(s_line.id, ring_half(i)), lit ? 255 : 30);
        ring_line = sweep;
        ring_beside = !sweep;
        frame[LED_IDX_TEAM1] = line_colour(s_line.id, 0);
        frame[LED_IDX_TEAM2] = line_colour(s_line.id, 1);
        centre_line = true;
    }
    // Peeking (off, showing the battery): the ring is dark, as it isn't in the game. On, the battery is only on the displays.
    if (s_pwr == PWR_PEEK) memset(ring, 0, sizeof ring);
    // Peek: holding fills the ring white towards power-on.
    if (s_pwr == PWR_PEEK && s_face.state && s_peek_hold) {
        ring_fill(ring, WHITE, 160, input_held_ms(&s_face), POWER_ON_HOLD_MS, 0);
    }
    if (identifying(now)) {
        for (int i = 0; i < 6; i++) ring[i] = ident_lit(now) ? WHITE : (rgb_t){0};
    }
    if ((int32_t)(s_denied_flash_until - now) > 0 || identifying(now)) ring_line = false;

    for (int i = 0; i < 6; i++) frame[RING_CW[i]] = ring[i];
    for (int i = 0; i < LED_COUNT_EXT; i++) frame[LED_IDX_EXT + i] = rgb_scale(ring[i * 6 / LED_COUNT_EXT], EXT_LEVEL);
    // (No per-switch highlight: to players the three switches are one lid, so the ring shows only
    // the hold animation, the same whichever switch is down.)

    // Idle 10 min+: every second ring and strip LED off (LED1/2 stay), still visible, less power.
    if (s_sparse && s_pwr != PWR_AUTO) {
        for (int i = 1; i < 6; i += 2) frame[RING_CW[i]] = (rgb_t){0};
        for (int i = 1; i < LED_COUNT_EXT; i += 2) frame[LED_IDX_EXT + i] = (rgb_t){0};
    }
    if (capture_dark()) memset(frame, 0, sizeof frame);
    int level = identifying(now) ? 255 : led_level();
    if (building) level = capture_level();
    // (A line's colours at full, but for the cap while BOOT is held; the strip follows the setting.)
    int line_level = led_curve(s_in[IN_BOOT].state ? BOOT_CAP_LED : 255);
    int beside = ring_beside ? beside_line_level(level) : level;
    for (int i = 0; i < LED_COUNT; i++) {
        bool line = i < LED_IDX_EXT && (i == LED_IDX_TEAM1 || i == LED_IDX_TEAM2 ? centre_line : ring_line);
        int l = line ? line_level : i != LED_IDX_TEAM1 && i != LED_IDX_TEAM2 ? beside : level;
        if (l < 255) frame[i] = rgb_scale(frame[i], l);
    }
    // Only send when something changed (saves the RMT transfer and lets the CPU sleep).
    static rgb_t last[LED_COUNT];
    if (s_last_frame_valid && memcmp(frame, last, sizeof frame) == 0) return;
    memcpy(last, frame, sizeof frame);
    s_last_frame_valid = 1;
    leds_show(frame, LED_COUNT);
}

static void fmt_clock(char *buf, size_t n, int32_t ms)
{
    int s = (ms + 999) / 1000;
    snprintf(buf, n, "%02d:%02d", s / 60, s % 60);
}

static void status_line(uint32_t now)
{
    char t1[8], t2[8];
    fmt_clock(t1, sizeof t1, s_val[0]);
    fmt_clock(t2, sizeof t2, s_val[1]);
    int vraw = 0, vpin = 0;
    sense_vsys_debug(&vraw, &vpin);
    int mf, mmin, mt;
    uint32_t adv;
    ble_buf_stats(&mf, &mmin, &mt, &adv);
    printf("[%7.1fs] %-4s %-7s mode=%d owner=%d T1=%s T2=%s hold=%4lums sw=%d%d%d boot=%d ped=%d%d "
           "vsys=%dmV (adc %d, pin %dmV) vbus=%dmV adc_rebuilds=%d ble=%d%s msys=%d/%d(min %d) acl=%d tx=%d adv=%lu disp_nak=%lu/%lu temp=%dC heap=%u stack_free=%u net_off=%lldms\n",
           now / 1000.0, PWR_NAME[s_pwr], state_name(), s_cfg.mode, s_owner + 1, t1, t2, (unsigned long)input_held_ms(&s_face),
           s_in[IN_FACE1].state, s_in[IN_FACE2].state, s_in[IN_FACE3].state, s_in[IN_BOOT].state,
           s_in[IN_PEDAL1].state, s_in[IN_PEDAL2].state, s_vsys_mv, vraw, vpin, s_vbus_mv, sense_adc_rebuilds(), ble_connections(),
           "", mf, mt, mmin, ble_acl_credits(), ble_tx_inflight(), (unsigned long)adv, (unsigned long)display_nak_count(0), (unsigned long)display_nak_count(1),
           s_temp_c, (unsigned)heap_caps_get_free_size(MALLOC_CAP_DEFAULT),
           (unsigned)uxTaskGetStackHighWaterMark(NULL),  // the game loop's: the least it has had spare (bytes)
           // network ms minus local ms: steps up whenever another button's clock is heard ahead (it only moves forward)
           (long long)(mesh_net_ms64() - esp_timer_get_time() / 1000));
}

static uint32_t now_ms(void) { return (uint32_t)(esp_timer_get_time() / 1000); }

static void power_pins_init(void)
{
    board_init();  // (the XIAO's RF switch)
#if BOARD_HAS_STAT_LED
    gpio_config_t led = {.pin_bit_mask = 1ULL << PIN_STAT_LED, .mode = GPIO_MODE_OUTPUT};
    gpio_config(&led);
    gpio_set_level(PIN_STAT_LED, STAT_LED_LEVEL(0));  // kept off: it's distracting through the case
#endif
#if BOARD_HAS_PWR_EN
    // PWR_EN (VSYS + 3V3_SW) starts low; power_set turns it on.
    gpio_config_t io = {.pin_bit_mask = 1ULL << PIN_PWR_EN, .mode = GPIO_MODE_OUTPUT};
    gpio_config(&io);
    // PWR_EN at the weakest drive (about 5 mA instead of the default 20): its edges into the load switch's
    // gate as slow as the pad allows, to rule out a hard step when VSYS and 3V3_SW come on. (The IO MUX
    // setting stays through light sleep, which keeps this pad as it is; the deep-sleep hold sets its own.)
    gpio_set_drive_capability(PIN_PWR_EN, GPIO_DRIVE_CAP_0);
    gpio_set_level(PIN_PWR_EN, 0);
    // CONFIG_PM_SLP_DISABLE_GPIO floats every pin during auto light sleep, which would let RQEN1
    // pull PWR_EN low and cut VSYS and 3V3_SW at every nap while on. Keep this one driven.
    gpio_sleep_sel_dis(PIN_PWR_EN);
#endif
}

static void startup_lights(void);
static void startup_test(void)
{
    AUDIO_PLAY(SLOT_EVENT, SND_STARTUP);
    startup_lights();
}
// Displays: all segments + colon. LEDs: red, green, blue across the chain (checks the GRB order and every
// LED). 750 ms; the first time after a USB reset (the end of a flash), 1.5 s, the displays held longer so it's
// easy to see which button was just written.
#define STARTUP_USB_HOLD_MS 750
static void startup_lights(void)
{
    static bool shown;
    uint8_t all[4] = {0xFF, 0xFF, 0xFF, 0xFF};
    display_set(0, all, disp_level(DISP_FULL));
    display_set(1, all, disp_level(DISP_FULL));
    static const rgb_t test[3] = {{60, 0, 0}, {0, 60, 0}, {0, 0, 60}};
    rgb_t frame[LED_COUNT];
    for (int c = 0; c < 3; c++) {
        for (int i = 0; i < LED_COUNT; i++) frame[i] = rgb_scale(test[c], led_curve(s_cfg.led_level));
        leds_show(frame, LED_COUNT);
        vTaskDelay(pdMS_TO_TICKS(250));
    }
    if (!shown && s_reset_reason == ESP_RST_USB) vTaskDelay(pdMS_TO_TICKS(STARTUP_USB_HOLD_MS));
    shown = true;
    s_last_frame_valid = 0;
}

// Light sleep accounting (awake_pm in the network status) and the debug "awake LED": the red
// status LED lit whenever the chip is out of light sleep, so every wake shows as a flash and a
// chip that never sleeps shows as a steady light. Both run in the idle task around each sleep.

static esp_err_t IRAM_ATTR sleep_enter_cb(int64_t expect_us, void *arg)
{
#if BOARD_HAS_STAT_LED
    if (s_awake_led && !s_stat_ident) gpio_ll_set_level(&GPIO, PIN_STAT_LED, STAT_LED_LEVEL(0));
#endif
    stats_wake_enter();
    return ESP_OK;
}

static esp_err_t IRAM_ATTR sleep_exit_cb(int64_t slept_us, void *arg)
{
    s_slept_us += (uint32_t)slept_us;
    stats_wake_exit((uint32_t)slept_us);
#if BOARD_HAS_STAT_LED
    if (s_awake_led && !s_stat_ident) gpio_ll_set_level(&GPIO, PIN_STAT_LED, STAT_LED_LEVEL(1));
#endif
    return ESP_OK;
}

static void awake_led_set(bool on)
{
    if (on == s_awake_led) return;
    s_awake_led = on;
#if BOARD_HAS_STAT_LED
    gpio_set_level(PIN_STAT_LED, STAT_LED_LEVEL(on));  // awake right now
#endif
    ESP_LOGI(TAG, "awake LED %s", on ? "on" : "off");
}

// Per mille of the time since the last call spent awake (not in light sleep).
static uint16_t awake_permille(void)
{
    static int64_t last_t;
    static uint32_t last_slept;
    int64_t t = esp_timer_get_time();
    uint32_t slept = s_slept_us;
    int64_t span = t - last_t;
    uint32_t d = slept - last_slept;
    last_t = t;
    last_slept = slept;
    if (span <= 0) return 1000;
    int64_t pm = 1000 - (int64_t)d * 1000 / span;
    return (uint16_t)(pm < 0 ? 0 : pm > 1000 ? 1000 : pm);
}

static void pm_init(void)
{
    esp_pm_lock_create(ESP_PM_NO_LIGHT_SLEEP, 0, "usb", &s_usb_lock);
    esp_pm_lock_create(ESP_PM_NO_LIGHT_SLEEP, 0, "reboot", &s_reboot_lock);
    esp_pm_config_t pm = {.max_freq_mhz = 160, .min_freq_mhz = 40, .light_sleep_enable = true};
    esp_err_t err = esp_pm_configure(&pm);
    if (err != ESP_OK) ESP_LOGW(TAG, "power management: %s", esp_err_to_name(err));
    esp_pm_sleep_cbs_register_config_t cbs = {.enter_cb = sleep_enter_cb, .exit_cb = sleep_exit_cb};
    err = esp_pm_light_sleep_register_cbs(&cbs);
    if (err != ESP_OK) ESP_LOGW(TAG, "light sleep callbacks: %s", esp_err_to_name(err));
    usb_lock_update(now_ms());
}

// ---------------------------------------------------------------- surviving a reset
// The game state is copied to RTC RAM every loop pass (a plain memory write, no flash wear). RTC RAM
// and the LP timer survive deep sleep and every reset but a power-on (a brown-out is a system reset on
// the C6, IDF's setting). So after a deep sleep, a brown-out, a crash or a USB reset the button carries
// on where it was, with the clocks advanced by the time it was away (a clock that ran out meanwhile
// wins). Every shutdown (off, any deep sleep) also writes it to flash, for a power-on (the cell
// swapped): then the time away is unknown, so the clocks come back paused. A reboot asked for from
// the page starts fresh. The checksum catches RAM that didn't survive.
#define SAVED_MAGIC (0x47414D45u ^ (uint32_t)sizeof(saved_game_t))  // changes with the layout
#define RESTORE_MAX_GAP_US (10ULL * 60 * 1000 * 1000)       // after a reset: longer means the timer can't be trusted
#define RESTORE_MAX_DEEP_US (60ULL * 24 * 3600 * 1000000)  // after a deep sleep
typedef struct {
    uint32_t magic;
    uint8_t mode, count_up, pwr;
    bool running, fresh, game_paused, game_was_running;
    int8_t owner, winner, next_pick;
    int32_t val[2];
    uint32_t owned_since;  // network ms (a line's retake and advance times; 0 unknown)
    uint64_t rtc_us;  // LP timer when saved
    uint32_t crc;     // over everything above
} saved_game_t;
static RTC_NOINIT_ATTR saved_game_t s_saved;

static uint32_t game_crc(const saved_game_t *g) { return esp_rom_crc32_le(0, (const uint8_t *)g, offsetof(saved_game_t, crc)); }

static void game_save_as(pwr_t pwr)
{
    s_saved = (saved_game_t){
        .magic = SAVED_MAGIC, .mode = game_mode(), .count_up = s_cfg.count_up, .pwr = (uint8_t)pwr,
        .running = s_running, .fresh = s_fresh, .game_paused = s_game_paused, .game_was_running = s_game_was_running,
        .owner = (int8_t)s_owner, .winner = (int8_t)s_winner, .next_pick = (int8_t)s_next_pick,
        .val = {s_val[0], s_val[1]}, .owned_since = s_owned_since ? net_of_local(s_owned_since) | 1 : 0, .rtc_us = esp_rtc_get_time_us(),
    };
    s_saved.crc = game_crc(&s_saved);
}
static void game_save(void) { game_save_as(s_pwr); }
// (rtc_us zeroed in the flash copy, so an unchanged game isn't written again at every sleep.)
static void game_save_flash(void)
{
    saved_game_t g = s_saved;
    g.rtc_us = 0;
    g.crc = game_crc(&g);
    config_blob_save("game", &g, sizeof g);
}
static void game_flash_clear(void) { config_blob_erase("game"); }

static bool game_fits(const saved_game_t *g)
{
    return g->magic == SAVED_MAGIC && g->crc == game_crc(g) && g->mode == game_mode() && g->count_up == s_cfg.count_up &&
           g->owner >= -1 && g->owner <= 1 && g->winner >= -1 && g->winner <= 1 && g->pwr <= PWR_AUTO;
}
static void game_apply(const saved_game_t *g)
{
    s_running = g->running;
    s_fresh = g->fresh;
    s_game_paused = g->game_paused;
    s_game_was_running = g->game_was_running;
    s_owner = g->owner;
    s_winner = g->winner;
    s_next_pick = g->next_pick;
    s_val[0] = g->val[0];
    s_val[1] = g->val[1];
    // (saved as network ms: network time is carried across the same resets as the RTC copy, the local ms aren't)
    s_owned_since = g->owned_since ? local_of_net(g->owned_since) | 1 : 0;
    s_owned_last = s_owner;
}

// After game_reset at boot. Returns the power state it was in (on or auto-off; off for the rest)
// when the RTC copy was used after a reset, or -1 (a deep sleep, flash or nothing: boot as usual).
// The firmware's own recovery restarts (BLE buffers starved) set this first: the game carries on as after a
// watchdog reset, not fresh as after the page's reboot.
#define KEEP_GAME_MAGIC 0x6b656570u
static RTC_NOINIT_ATTR uint32_t s_keep_game;
static void restart_keeping_game(void)
{
    s_keep_game = KEEP_GAME_MAGIC;
    esp_restart();
}

static int game_restore(uint32_t now, bool from_deep, bool new_firmware)
{
    esp_reset_reason_t why = (esp_reset_reason_t)s_reset_reason;
    bool keep = why == ESP_RST_SW && s_keep_game == KEEP_GAME_MAGIC;
    s_keep_game = 0;
    bool reset = why == ESP_RST_BROWNOUT || why == ESP_RST_PANIC || why == ESP_RST_INT_WDT ||
                 why == ESP_RST_TASK_WDT || why == ESP_RST_WDT || why == ESP_RST_USB || keep;
    if ((why == ESP_RST_SW && !keep) || new_firmware) return -1;  // the page's reboot (or a new image): fresh
    if ((from_deep || reset) && game_fits(&s_saved)) {
        game_apply(&s_saved);
        // The time away, from the LP timer (if it went backwards or jumped, it was reset: skip).
        uint64_t t = esp_rtc_get_time_us();
        uint64_t max = from_deep ? RESTORE_MAX_DEEP_US : RESTORE_MAX_GAP_US;
        uint32_t gap = t > s_saved.rtc_us && t - s_saved.rtc_us < max ? (uint32_t)((t - s_saved.rtc_us) / 1000) : 0;
        if (gap) game_tick(now, gap);  // a clock that ran out meanwhile wins now
        ESP_LOGI(TAG, "game state restored (%s, owner %d, %ld/%ld ms, %lu s away)", state_name(), s_owner + 1,
                 (long)s_val[0], (long)s_val[1], (unsigned long)(gap / 1000));
        if (from_deep) return -1;
        return s_saved.pwr == PWR_ON || s_saved.pwr == PWR_AUTO ? s_saved.pwr : PWR_OFF;  // a peek goes back to off
    }
    saved_game_t g;
    if (config_blob_load("game", &g, sizeof g) && game_fits(&g)) {
        game_apply(&g);
        if (game_mode() != MODE_TEAMS) s_running = false;  // how long it was away is unknown
        s_owned_since = 0;  // after a power-on network time started again: unknown
        ESP_LOGI(TAG, "game state restored from flash (%s, owner %d, %ld/%ld ms), clocks paused", state_name(),
                 s_owner + 1, (long)s_val[0], (long)s_val[1]);
    }
    return -1;
}

// BLE and the network. Not at boot: a start that only peeks or goes back to deep sleep never needs them.
static void radio_start(void)
{
    if (s_radio) return;
    s_radio = true;
    if (s_wlog_cur) s_wlog_cur->went |= 0x80;
    char name[24];
    if (s_cfg.name[0]) snprintf(name, sizeof name, "%s", s_cfg.name);
    else default_name(name, sizeof name);
    ESP_LOGI(TAG, "radio on (%s)", PWR_NAME[s_pwr]);
    diag_radio(DIAG_RADIO_START);  // (arms the guard: see diag.h)
    ble_init(name);  // (Wi-Fi, for FTM, waits for the mesh: wifi_gate in mesh.c)
    slog_init();
    scan_apply();
    diag_radio(DIAG_RADIO_MESH);
    ble_publish_config(&s_cfg, sizeof s_cfg);
    mesh_init(on_mesh_ev);
    mesh_on_turn_on(on_turn_on);
    mesh_setting_update();
    diag_radio(DIAG_RADIO_DONE);
    if (rec_n()) diag_ev(DEV_REC, DIAG_REC_CLEAR, (uint16_t)rec_n());  // started (the run's count stays: REC_WINDOW_MS)
}

// A wake from overdischarge (app_main, before anything starts). PWR_EN stays off and nothing else is
// powered: the only reading is VSYS, which with USB is the charger's output. Every path ends in a sleep:
// overdischarge again (at least OVER_SOON_MS, or until USB appears), or dead for DEAD_FIRST_MS.
// USB betrayal: VBUS can read digitally high from a supply too weak to charge the cell through the body
// diode. While USB reads high, overdischarge wakes on its timer only, never on USB, so a bad supply can't
// make it spend a start's energy over and over for nothing (OVER_SOON_MS while VSYS shows it charging,
// OVER_RETRY_MS otherwise); after a USB that came and went, the timer only too. Don't relax this to make
// recovery quicker: avoid reaching overdischarge instead (the entry run, OVER_CONFIRM_N).
// Out to dead: PWR_EN stays off for DEAD_FIRST_MS (the body diode charging meanwhile), then dead's first
// reading, with PWR_EN on; if that's still under BATT_OVER_MV it's straight back here (s_over_prob), with
// USB on the 15 min timer.
static void over_wake(bool by_usb)
{
    s_cell_lvl = BATT_OVER;
    if (!on_usb()) {
        // Timer, USB gone: wait for USB to appear. USB appeared and went already: the timer only.
        s_over_timer_ms = by_usb ? OVER_RETRY_MS : 0;
        sleep_now(DEEP_OVER, true);
    }
    int mv = sense_vsys_mv();
    wake_log_batt(mv);
    ESP_LOGW(TAG, "overdischarge, USB: VSYS %d mV with PWR_EN off", mv);
    if (mv >= OVER_EXIT_MV) {
        s_cell_lvl = BATT_DEAD;
        s_dead_first = true;
        over_prob_set(true);
        over_save();
        sleep_now(DEEP_DEAD, true);
    }
    s_over_timer_ms = mv >= OVER_SOON_MV ? OVER_SOON_MS : OVER_RETRY_MS;
    sleep_now(DEEP_OVER, true);
}

// Serial commands on the USB console, for testing without the page. A line "f<0-7>" sets the scan flags
// (1 scan, 2 report, 4 FTM ranging) as the page's settings would (saved); "u0" lets it light-sleep on USB
// power, as on a battery (a test: the USB port stops until a restart, e.g. the page's Reboot); "r" restarts;
// "wipe" erases the timeline and restarts (all of them at once, or they fill each other in again);
// "n" prints the network time; "j" moves the network time a random 0-30 s on, as a badly kept clock would (an RC
// timer overnight): how fast does the network agree again? "hw ..." shows or sets the unit's hardware record (board.c).
// Polled from the game loop, straight from the USB block's receive FIFO (the console has no driver installed
// to read it).
static void serial_cmd_poll(uint32_t now)
{
    static char line[24];
    static int n;
    uint8_t c;
    while (usb_serial_jtag_ll_rxfifo_data_available() && usb_serial_jtag_ll_read_rxfifo(&c, 1) == 1) {
        if (c != '\r' && c != '\n') {
            if (n < (int)sizeof line - 1) line[n++] = (char)c;
            continue;
        }
        line[n] = 0;
        int len = n;
        n = 0;
        if (!len) continue;
        if (board_hw_cmd(line)) {
            // (the unit's hardware record: board.c)
        } else if (line[0] == 'f' && line[1] >= '0' && line[1] <= '7' && !line[2]) {
            config_t cfg = s_cfg;
            cfg.scan_flags = (uint8_t)((cfg.scan_flags & ~(CONFIG_SCAN | CONFIG_REPORT | CONFIG_FTM)) | (line[1] - '0'));  // (the rest kept)
            ESP_LOGW(TAG, "serial: scan flags %u", cfg.scan_flags);
            apply_config(&cfg, now);
        } else if (!strcmp(line, "a0") || !strcmp(line, "a1")) {
            ESP_LOGW(TAG, "serial: advert and scan trace %s", line[1] == '1' ? "on (until a restart)" : "off");
            scan_trace(line[1] == '1');
        } else if (!strcmp(line, "n")) {
            // The network time, at once (polled each game-loop pass: a PC times its question and this answer, and
            // keeps the answers that came back quickest, to compare the buttons' network clocks).
            ESP_LOGW(TAG, "NET %lld", (long long)mesh_net_ms64());
        } else if (!strcmp(line, "j")) {
            int64_t j = (int64_t)(esp_random() % 30000);
            mesh_time_floor(mesh_net_ms64() + j);
            ESP_LOGW(TAG, "serial: network time moved on %lld ms, now %lld", (long long)j, (long long)mesh_net_ms64());
        } else if (!strcmp(line, "u0") || !strcmp(line, "u1")) {
            s_usb_mode = line[1] == '0' ? USB_IGNORE : USB_KEEP;
            ESP_LOGW(TAG, "serial: USB power %s", s_usb_mode == USB_IGNORE ? "ignored: light sleep as on a battery, off the USB bus (a restart, or op 26, undoes it)" : "keeps it awake");
        } else if (!strcmp(line, "s0") || !strcmp(line, "s1")) {
            ESP_LOGW(TAG, "serial: BLE stress test %s", line[1] == '1' ? "on (until a restart)" : "off");
            ble_set_stress(line[1] == '1');
        } else if (!strcmp(line, "b")) {
            ESP_LOGW(TAG, "serial: telling linked buttons we have no events (they all send their catch-up)");
            mesh_pretend_behind();
        } else if (!strcmp(line, "c")) {
            ESP_LOGW(TAG, "serial: whole event log to every button link again (catch-up load)");
            mesh_replay_all();
        } else if (!strcmp(line, "wipe")) {
            // (the others give it their copies again unless they're wiped in the same moment)
            ESP_LOGW(TAG, "serial: timeline wiped, restarting");
            tlog_wipe();
            esp_restart();
        } else if (!strcmp(line, "r")) {
            ESP_LOGW(TAG, "serial: restart");
            esp_restart();
        } else {
            ESP_LOGW(TAG, "serial: '%s'? f<0-7> scan flags (1 scan, 2 report, 4 FTM), n network time, j network time jump, u0 light sleep on USB power, a1 advert/scan trace, s1 BLE stress, c catch-up push, b catch-up pull, r restart, hw hardware record", line);
        }
    }
}

// A crash (panic, a watchdog, the LP watchdog catching a frozen loop) while light sleep was allowed while on, peeking
// or auto-off: the stay-awake setting goes back on (saved, so the page shows it), in case light sleep is what froze
// it. Not after a crash while held awake or switched off (off light-sleeps as main does), a brown-out or a restart.
static void stay_awake_after_crash(void)
{
    esp_reset_reason_t why = (esp_reset_reason_t)s_reset_reason;
    bool crash = why == ESP_RST_PANIC || why == ESP_RST_INT_WDT || why == ESP_RST_TASK_WDT || why == ESP_RST_WDT ||
                 why == ESP_RST_CPU_LOCKUP;
    bool was = s_sleep_on_mark == SLEEP_ON_MARK;
    s_sleep_on_mark = 0;
    if (!crash || !was || !(s_cfg.scan_flags & CONFIG_SLEEP_ON)) return;
    s_cfg.scan_flags &= (uint8_t)~CONFIG_SLEEP_ON;
    config_save(&s_cfg);
    diag_ev(DEV_STAY_AWAKE, (uint8_t)why, 0);
    ESP_LOGW(TAG, "crash (reset reason %d) with light sleep allowed while on: stay awake while on is set again", why);
}

static bool s_ship_held;  // woken from shipping, by a hold that lasted SHIP_HOLD_MS
void app_main(void)
{
    s_reset_reason = (uint8_t)esp_reset_reason();
    // RTC RAM that hasn't been through a power-on reset can hold anything (a cell plugged in can
    // come up as a brown-out reset), so the count is only trusted next to its check word.
    bool count_ok = s_boot_check == (s_boot_count ^ s_restart_reason ^ BOOT_CHECK);
    if (s_reset_reason == ESP_RST_POWERON || !count_ok) s_boot_count = 0;
    if (s_reset_reason != ESP_RST_DEEPSLEEP || !count_ok) {
        s_boot_count++;
        s_restart_reason = s_reset_reason;
        s_restart_rtc_us = esp_rtc_get_time_us();
    }
    s_boot_check = s_boot_count ^ s_restart_reason ^ BOOT_CHECK;
    diag_init(s_reset_reason, s_boot_count);
    diag_set_hang_hook(rec_on_hang);
    // Radio-start fault recovery (see s_rec_n). The start after the fault's panic reset deep-sleeps (below,
    // once the fault is saved), waking only on the timer; that wake carries on as the panic reset would have.
    if (s_reset_reason == ESP_RST_POWERON || !rec_valid()) rec_reset();
    if (s_reset_reason == ESP_RST_DEEPSLEEP && s_rec_slept == 1) {
        rec_slept_set(2);
        diag_ev(DEV_REC, DIAG_REC_WOKE, (uint16_t)s_rec_n);
        ESP_LOGW(TAG, "radio fault %lu: out of the recovery sleep", (unsigned long)s_rec_n);
        s_reset_reason = ESP_RST_PANIC;
    }
    // Any wake from deep sleep (low battery or shipping mode) counts, whatever woke it: one that
    // isn't a lid press or USB must not come up on.
    bool from_deep = s_reset_reason == ESP_RST_DEEPSLEEP;
    if (from_deep)
        ESP_LOGW(TAG, "woke from deep sleep: cause %d, ext1 pins 0x%llx", (int)esp_sleep_get_wakeup_cause(),
                 (unsigned long long)esp_sleep_get_ext1_wakeup_status());
    // The LP pads held through the last deep sleep (sleep_now), back to the digital pins. At every start:
    // a hold also lasts through any reset but a power-on.
    for (int i = 0; i <= 7; i++) {
        rtc_gpio_hold_dis((gpio_num_t)i);
        rtc_gpio_deinit((gpio_num_t)i);
    }
    power_pins_init();
    inputs_init();
    sense_init();
    s_usb = sense_vbus_present();
    if (s_lid_check != lid_seal() || s_lid_step > SHIP_NUMB) s_lid_step = s_lid_closed = 0, s_lid_check = lid_seal();
    // Shipping, the lid or a step's timer: the steps of a hold go back to sleep in here, before anything else is
    // loaded (no battery reading, not in the wake log). A new press goes on, once, for the reading; so does one that
    // has been held long enough. (USB appearing or going isn't a step: the usual way, below.)
    if (from_deep && deep_kind_saved() == DEEP_SHIP) {
        esp_sleep_wakeup_cause_t cause = esp_sleep_get_wakeup_cause();
        uint64_t pins = cause == ESP_SLEEP_WAKEUP_EXT1 ? esp_sleep_get_ext1_wakeup_status() : 0;
        if (cause == ESP_SLEEP_WAKEUP_TIMER || (pins && !(pins & pin_bit(PIN_VBUS_SENSE)))) s_ship_held = ship_wake();
    }
    mesh_time_init(s_reset_reason != ESP_RST_POWERON);
    ESP_LOGI(TAG, "capture button firmware, board " BOARD_NAME "; reset reason %d%s, boot %lu since power-on", s_reset_reason,
             s_reset_reason == ESP_RST_BROWNOUT ? " (BROWN-OUT)" : from_deep ? " (woke from deep sleep)" : "",
             (unsigned long)s_boot_count);
    config_load(&s_cfg);
    board_hw_load();  // (NVS is up; the radio isn't yet)
    stay_awake_after_crash();
    // The timeline log (after the network time: a new sector is stamped with it). After a power-on network time
    // starts from 0: on from the newest logged event instead, so this button's events stay in order.
    int64_t newest_logged = tlog_init();
    if (newest_logged) mesh_time_floor(newest_logged + 1);
    over_restore();  // (before the first reading)
    bool new_firmware = config_firmware_changed();
    if (new_firmware) {
        // A new image starts its diagnostics clean: the RTC record, the fault list, the wake log, the fault count.
        diag_clear();
        wake_log_clear();
        rec_reset();
    } else {
        uint8_t wlog[8 + WAKE_LOG_N * sizeof(wake_log_t)];
        diag_persist(wlog, wake_log_read(wlog, sizeof wlog));  // (after an abnormal reset only)
    }
    if (s_rec_n && s_rec_slept == 0 && s_reset_reason != ESP_RST_DEEPSLEEP) {
        // The start after a radio fault's panic: deep sleep before anything else starts (no radio; PWR_EN
        // driven low, then held low by its pull-down), only the timer armed.
        rec_slept_set(1);
        diag_ev(DEV_REC, DIAG_REC_SLEEP, (uint16_t)s_rec_n);
        ESP_LOGW(TAG, "radio fault %lu in a row: recovery deep sleep %d ms", (unsigned long)s_rec_n, REC_SLEEP_MS);
        esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
        esp_sleep_enable_timer_wakeup((uint64_t)REC_SLEEP_MS * 1000);
        esp_deep_sleep_start();
    }
    if (!config_blob_load("line2", &s_line, sizeof s_line) || !in_line()) memset(&s_line, 0, sizeof s_line);
    // A line joined before 2026-12-20 set the mode setting to teams-only (prev_mode kept the button's own): put it
    // back, once; a line no longer changes the setting.
    if (in_line() && s_cfg.mode == MODE_TEAMS && s_line.prev_mode != MODE_TEAMS && s_line.prev_mode <= MODE_TWO_TIMERS) {
        s_cfg.mode = s_line.prev_mode;
        config_save(&s_cfg);
        ESP_LOGI(TAG, "line: the mode setting back to %u (a line no longer sets it to teams-only)", s_cfg.mode);
    }
    if (!config_blob_load("place", &s_place, sizeof s_place) || s_place.mode > PLACE_MOBILE) memset(&s_place, 0, sizeof s_place);
    ble_set_mobile(s_place.mode == PLACE_MOBILE);
    if ((s_place.flags & PLACE_HAS_POS) && !(s_place.flags & PLACE_XY)) {
        // A latitude and longitude kept by a build before 2026-12-09: wiped (the mode stays).
        s_place.flags = 0;
        s_place.x = s_place.y = 0;
        config_blob_save("place", &s_place, sizeof s_place);
    }
    {  // (a build from 2026-12-08 kept the FTM offset in a blob of its own: into the settings, once)
        int16_t off;
        if (config_blob_load("ftmcal", &off, sizeof off)) {
            if (!s_cfg.ftm_offset_cm) { s_cfg.ftm_offset_cm = off; config_save(&s_cfg); }
            config_blob_erase("ftmcal");
        }
    }
    s_intent = (intent_t)config_load_power();
    awake_led_set(s_cfg.awake_led);
    if (s_reset_reason == ESP_RST_POWERON || s_reset_reason == ESP_RST_BROWNOUT) cell_set(CELL_UNKNOWN);  // (see usb_maybe_no_cell)
    if (s_reset_reason == ESP_RST_BROWNOUT) {
        // Don't brown out again on the startup sound: half amplitude (-6 dB) and 50 % LED duty
        // until changed (not saved, so the stored settings are untouched).
        if (s_cfg.volume > BROWNOUT_CAP_VOL) s_cfg.volume = BROWNOUT_CAP_VOL;
        if (s_cfg.led_level > BROWNOUT_CAP_LED) s_cfg.led_level = BROWNOUT_CAP_LED;
        ESP_LOGW(TAG, "brown-out reset: volume -6 dB and LEDs 50 %% for now");
    }
    {
        // A deep-sleep wake that isn't a lid press or USB (the battery check, or anything unexpected) goes
        // straight back, before the radio, the speaker or the LEDs are started: about a tenth of the
        // energy of a full start, no advertising, and no radio calibration to sag a weak cell. (It used to
        // start BLE first: a fast run of wakes showed as a button that advertised but couldn't be connected
        // to.) Each wake is counted, with its cause, for the page.
        esp_sleep_wakeup_cause_t cause = esp_sleep_get_wakeup_cause();
        uint64_t pins = cause == ESP_SLEEP_WAKEUP_EXT1 ? esp_sleep_get_ext1_wakeup_status() : 0;
        bool press = pins & (pin_bit(PIN_FACE1) | pin_bit(PIN_FACE2) | pin_bit(PIN_FACE3)) & ~(uint64_t)s_lid_closed;
        bool usb_pin = pins & pin_bit(PIN_VBUS_SENSE);
        wake_record(!from_deep, cause == ESP_SLEEP_WAKEUP_TIMER ? WAKE_TIMER : press ? WAKE_LID : usb_pin ? WAKE_USB
                                : cause == ESP_SLEEP_WAKEUP_EXT1 ? WAKE_EXT1_NONE : WAKE_OTHER);
        int kind = deep_kind_saved();
        wake_log_start(s_reset_reason, (uint8_t)cause, (uint8_t)pins, (uint8_t)((from_deep && kind >= 0 ? kind : 0xF) | s_intent << 4));
        if (from_deep && kind == DEEP_OVER) over_wake(usb_pin);  // (never returns)
        if (s_ship_held) press = true;
        if (from_deep && kind >= 0) {
            // The level it slept at, so the hysteresis carries on (shipping: unknown). Then a reading (PWR_EN
            // is allowed in every level but overdischarge) and the level decides; only a press, or USB
            // appearing, goes on to start anything.
            if (kind == DEEP_DEAD) s_cell_lvl = BATT_DEAD;
            else if (kind == DEEP_LOW) s_cell_lvl = BATT_LOW;
            batt_rest(read_batt_rest(), now_ms());
            batt_level_t l = batt_level();
            bool appeared = usb_pin && on_usb();
            ESP_LOGI(TAG, "%s sleep: battery %d mV (%s), wake %lu", DEEP_NAME[kind], s_batt_mv, BATT_LEVEL_NAME[l], (unsigned long)s_wakes);
            if (l == BATT_DEAD && !press) sleep_now(DEEP_DEAD, true);  // (dead with a press: "bAtt Lo", below)
            if (!press && !appeared) sleep_now(kind == DEEP_DEAD ? DEEP_LOW : (deep_t)kind, true);
            if (press && !s_ship_held && l < BATT_DEAD) {
                // Shipping: a new press, so asleep again for the hold. Low: the hold is waited out here, dark, as in off.
                if (kind == DEEP_SHIP) ship_sleep(any_face_raw() ? SHIP_HOLD : SHIP_DEAF, lp_now_ms() + SHIP_HOLD_MS, 0);
                if (lid_wait(false, OFF_PEEK_HOLD_MS)) sleep_now(DEEP_LOW, true);
            }
        }
    }
    sounds_init();
    admin_sounds_init();
    gamma_init();
    display_init();
    leds_init();
    audio_init();
    volume_apply();
    synth_set_plain_gain(medieval() ? PLAIN_GAIN_MEDIEVAL : 256);
    s_vbus_mv = sense_vbus_mv();
    pm_init();
    wake_init();
    ble_set_notify_task(xTaskGetCurrentTaskHandle());  // BLE events wake the game loop
    ftm_set_notify_task(xTaskGetCurrentTaskHandle());  // and ranging results
    ble_set_wakes_reader(wake_log_read);
    ble_set_usb_reader(usb_debug_read);
    // (BLE and the network start in the loop, once it's on, auto-off or off: see radio_start.)

    uint32_t last = now_ms();
    game_reset(last);
    int restored = game_restore(last, from_deep, new_firmware);
    if (s_owned_last == -2) {  // nothing restored: when its owner last changed isn't known
        s_owned_last = s_owner;
        s_owned_since = 0;
    }
    batt_rest(read_batt_rest(), last);
    uint32_t faults = rec_n();
    if (rec_blocked() || (faults && batt_level() >= BATT_LOW)) {
        s_radio_block = true;
        diag_ev(DEV_REC, DIAG_REC_BLOCKED, (uint16_t)faults);
        ESP_LOGW(TAG, "radio fault %lu in a row (battery %s): radio left off until turned on", (unsigned long)faults,
                 BATT_LEVEL_NAME[batt_level()]);
    }

    // Where to come up. Nothing here turns it on except the saved choice being on (or a new
    // firmware image, so a flash shows the startup test). Out of deep sleep, see deep_sleep().
    ESP_LOGI(TAG, "power choice %s%s, battery %d mV (%s)", INTENT_NAME[s_intent], new_firmware ? ", new firmware" : "",
             s_batt_mv, BATT_LEVEL_NAME[batt_level()]);
    s_pwr = PWR_PEEK;  // nothing set up yet, so the first power_set does it all (quietly: peripherals are off)
    s_pwr_unset = true;
    if (from_deep) {
        int kind = deep_kind_saved();
        if (kind < 0) kind = s_intent == INTENT_SHIP ? DEEP_SHIP : s_intent == INTENT_ON ? DEEP_DEAD : DEEP_LOW;
        esp_sleep_wakeup_cause_t cause = esp_sleep_get_wakeup_cause();
        uint64_t pins = cause == ESP_SLEEP_WAKEUP_EXT1 ? esp_sleep_get_ext1_wakeup_status() : 0;
        bool press = s_ship_held || (pins & (pin_bit(PIN_FACE1) | pin_bit(PIN_FACE2) | pin_bit(PIN_FACE3)) & ~(uint64_t)s_lid_closed);
        // On USB out of a battery sleep: charging, so back as it was (auto-off, or off after a peek).
        bool plugged = on_usb() && ((pins & pin_bit(PIN_VBUS_SENSE)) || kind != DEEP_SHIP);
        ESP_LOGI(TAG, "%s sleep, woken by %s", DEEP_NAME[kind],
                 press ? "a press" : plugged ? "USB" : cause == ESP_SLEEP_WAKEUP_TIMER ? "the battery check" : "USB going (or nothing)");
        if (batt_level() >= BATT_DEAD) {  // dead (on USB too): no peek, no sound; a press shows "bAtt Lo"
            if (press) show_low_and_sleep(DEEP_DEAD);
            deep_sleep(DEEP_DEAD);
        }
        diag_ev(DEV_COME, 0, DIAG_COME_DEEP | (uint16_t)(press | plugged << 1) << 8);
        if (plugged && kind != DEEP_SHIP && s_intent == INTENT_ON) power_set(PWR_AUTO, last);
        else if (plugged) power_set(PWR_PEEK, last);
        else if (s_ship_held) {
            if (!ship_handshake()) deep_sleep(DEEP_SHIP);
            rec_user_on();
            last = now_ms();
            power_set(PWR_ON, last);
        } else if (press) power_set(PWR_PEEK, last);  // (from dead too, once a reading is back above dead)
        else deep_sleep((deep_t)kind);  // the battery check (still not overdischarged), or USB gone
        if (s_pwr == PWR_PEEK && any_face_raw()) {  // the hold that woke it, still going: not a press of the peek's
            s_face.state = true;
            s_face.press_ms = s_face.last_active_ms = now_ms();
        }
        if (s_pwr == PWR_PEEK && press) ask_start(now_ms());  // (held long enough: low; not on USB's peek)
    } else {
        bool coming_on = restored >= 0 ? restored != PWR_OFF : new_firmware || s_intent == INTENT_ON;
        if (rec_blocked()) coming_on = false;  // third radio fault in a run: off (the low sleep), no radio
        int d = batt_deep(!coming_on);
        if (d >= 0) deep_sleep((deep_t)d);
        diag_ev(DEV_COME, (uint8_t)s_intent, (uint16_t)((restored >= 0 ? DIAG_COME_RESTORED : new_firmware ? DIAG_COME_NEW_FW
                                               : s_intent == INTENT_ON ? DIAG_COME_INTENT_ON : s_intent == INTENT_SHIP ? DIAG_COME_SHIP
                                               : DIAG_COME_INTENT_OFF) | (uint16_t)(uint8_t)restored << 8));
        if (restored >= 0) power_set((pwr_t)restored, last);  // a crash, brown-out or USB reset: carry on
        else if (new_firmware || s_intent == INTENT_ON) power_set(PWR_ON, last);
        else if (s_intent == INTENT_SHIP) deep_sleep(DEEP_SHIP);
        else power_set(PWR_OFF, last);
        // Second radio fault in a row: start it as on does, with the peripherals powered and the displays
        // and LEDs lit (no sound), then back to the mode it's in.
        if (faults == 2 && !s_radio_block && s_pwr != PWR_PEEK) {
            diag_ev(DEV_REC, DIAG_REC_LIGHTS, (uint16_t)faults);
            ESP_LOGW(TAG, "radio fault 2 in a row: on-style radio start");
            bool was_on = s_periph_on;
            periph_power(true);
            startup_lights();
            int32_t wait = (int32_t)(s_radio_not_before - now_ms());  // (not within PWR_EN_RADIO_MS of a rise)
            if (wait > 0) vTaskDelay(pdMS_TO_TICKS(wait) + 1);
            radio_start();
            s_last_frame_valid = 0;
            if (!was_on) periph_power(false);
        }
    }
    ESP_LOGI(TAG, "VSYS %d mV, VBUS %d mV, display NAKs %lu/%lu", s_vsys_mv, s_vbus_mv,
             (unsigned long)display_nak_count(0), (unsigned long)display_nak_count(1));

    uint32_t boot_skip_press = 0;
    uint32_t next_led = 0, next_disp = 0, next_adc = 0, next_status = 0, next_refresh = 0, next_ble = 0;
    bool ignore_face = false;
    pwr_t prev_pwr = s_pwr;
    // The radio waits RADIO_START_DELAY_MS past the start-up (it used to start on the first pass, about
    // 150 ms after a reset: the starts that hung after a reset in off; on, the startup test delays it).
    {
        uint32_t t = now_ms() + RADIO_START_DELAY_MS;  // (or later: a PWR_EN rise just now, see pwr_en_write)
        if ((int32_t)(t - s_radio_not_before) > 0) s_radio_not_before = t;
    }

    for (;;) {
        // Short sleeps while someone is pressing, longer when idle, 1 s when
        // off. A face press wakes the loop at once either way.
        uint32_t t = now_ms();
        bool busy = s_face.state || s_in[IN_BOOT].state || t - s_face.last_active_ms < 1000;
        // Off with nobody connected, the only timed job is the battery check (hourly): the loop sleeps
        // until then. Lid presses, BOOT and BLE events (a phone connecting, its frames) wake it at once.
        // With a connection it runs at least once a second for the heartbeats, but frames arriving run
        // it anyway and restart that wait, so it mostly runs when the radio has woken the chip already.
        uint32_t period;
        if (s_pwr == PWR_AUTO) {
            // Auto-off: the game and the network run as when on, but nothing is shown: wake for the
            // display flash (and its end), else once a second. Presses and BLE wake it at once.
            int32_t until = (int32_t)((s_flash_until ? s_flash_until : s_next_flash) - t);
            int32_t most = s_flash_until && s_winner >= 0 ? 20 : 1000;  // a won game's flash blinks
            period = busy ? LOOP_MS : until < 1 ? 1 : until > most ? (uint32_t)most : (uint32_t)until;
            // While a link has events or a page's history to send: about once a connection interval, so its
            // frames keep going (a pass sends at most one per link; waiting out the second, one a second).
            int32_t send = mesh_send_in(t);
            if (send >= 0 && (uint32_t)send < period) period = send < 1 ? 1 : (uint32_t)send;
        } else if (s_pwr != PWR_OFF) {
            // On: every pass is a wake, so with nobody pressing only as often as what's shown changes: on every edge
            // of the colon's blink (the slower blinks' edges are on them too) and once between. (20 ms until
            // 2026-12-29: about a sixth of the time awake while on.)
            int32_t w = s_running && s_owner >= 0 && s_winner < 0 ? to_win_ms(s_owner) : -1;
            bool moving = s_pwr != PWR_ON || line_showing(t) || s_winner >= 0 || (w >= 0 && w <= 61000);
            uint32_t in = t % BLINK_HALF_MS;
            period = busy ? LOOP_MS : moving ? LOOP_STEP_MS : (in < BLINK_HALF_MS / 2 ? BLINK_HALF_MS / 2 : BLINK_HALF_MS) - in;
            int32_t send = mesh_send_in(t);  // (as in auto-off)
            if (send >= 0 && (uint32_t)send < period) period = send < 1 ? 1 : (uint32_t)send;
        }
        else if (ble_connections() || s_factory_off_at) period = 1000;
        else {
            int32_t until = (int32_t)(s_next_batt_check - t);
            period = until < 1000 ? 1000 : until > (int32_t)OFF_BATT_CHECK_MS ? OFF_BATT_CHECK_MS : (uint32_t)until;
        }
        // (off with a clock running: up at the moment it runs out, so the win is logged at its time)
        int32_t win = s_pwr == PWR_OFF && s_running && s_owner >= 0 && s_winner < 0 ? to_win_ms(s_owner) : -1;
        if (win >= 0 && (uint32_t)win < period) period = win < 1 ? 1 : (uint32_t)win;
        if (s_pwr == PWR_OFF && s_tl_on && s_winner != s_tl.winner) period = 20;  // (and the pass that logs it)
        // Off, the lid pressed: asleep until it opens (the switches wake it, see wake_rearm) or, while the hold still
        // counts towards a peek, until that's reached; open, until it has been for DEBOUNCE_MS (closing wakes it).
        if (s_pwr == PWR_OFF && s_face.state && (s_off_press || !s_face_closed)) {
            int32_t until = (int32_t)((s_face_closed ? s_face.press_ms + OFF_PEEK_HOLD_MS : s_face.last_active_ms + DEBOUNCE_MS) - t);
            if (until < 1) until = 1;
            if ((uint32_t)until < period) period = (uint32_t)until;
        }
        if (s_pwr != PWR_OFF) {  // (ranging's next step: its turns keep time)
            int32_t w = ftm_wake_in(mesh_net_ms64());
            if (w >= 0 && (uint32_t)w < period) period = w < 1 ? 1 : (uint32_t)w;
        }
        int32_t radio_in = (int32_t)(s_radio_not_before - t);  // (off sleeps long: wake for the radio's start)
        if (!s_radio && !s_radio_block && s_pwr != PWR_PEEK && batt_level() < BATT_DEAD && radio_in >= 0 &&
            (uint32_t)radio_in < period)
            period = radio_in < 1 ? 1 : (uint32_t)radio_in;
        int32_t edge = ident_next_ms(t);  // identify: wake on its start and each flash edge
        if (edge >= 0 && (uint32_t)edge < period) period = edge < 1 ? 1 : (uint32_t)edge;
        if (update_on_trial() && period > 1000) period = 1000;  // (off sleeps long: its first 10 s with the radio)
        wake_rearm();  // (last thing before the wait: a switch that moves from here on wakes it at once)
        if (s_pwr == PWR_OFF && s_face.state && any_face_raw() != s_face_closed) period = 1;  // (moved since this pass's look)
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(period));
        uint32_t now = now_ms();
        uint32_t dt = now - last;
        last = now;

        // Inputs.
        bool any_face = false;
        for (int i = 0; i < IN_COUNT; i++) {
            bool raw = pin_low(s_in[i].pin);
            if (i <= IN_FACE3) any_face |= raw;
            int e = input_update(&s_in[i], raw, now);
            if (e) ESP_LOGI(TAG, "%s %s", s_in[i].name, e > 0 ? "down" : "up");
            if (e && i == IN_BOOT) volume_apply();  // the BOOT-held cap on or off (the LEDs read it per frame)
            if (e > 0 && i <= IN_FACE3 && s_pwr == PWR_ON && !medieval()) AUDIO_PLAY(SLOT_SW1 + i, SND_SW[i]);
            if (e > 0 && i == IN_BOOT && audio_pcm_playing()) {
                audio_pcm_stop();
                boot_skip_press = s_in[IN_BOOT].press_ms;  // that press only stops the clip
            }
            else if (e > 0 && i == IN_BOOT && s_pwr != PWR_OFF) AUDIO_PLAY(SLOT_DIAG, SND_OFF_WARN);
            if (e < 0 && i == IN_BOOT && s_boot_off_done != s_in[IN_BOOT].press_ms) audio_stop(SLOT_DIAG);
        }
        // BOOT held: "HoLd" / "oFF" with a falling tone, off at 3 s (no need to
        // let go). Still held at 8 s: default settings (it wakes briefly to say so).
        s_boot_off_showing = false;
        if (s_in[IN_BOOT].state && boot_skip_press != s_in[IN_BOOT].press_ms) {
            uint32_t held = input_held_ms(&s_in[IN_BOOT]);
            uint32_t press = s_in[IN_BOOT].press_ms;
            s_boot_off_showing = s_pwr != PWR_OFF && held < BOOT_OFF_MS;
            if (held >= BOOT_OFF_MS && s_boot_off_done != press) {
                s_boot_off_done = press;
                switch_off(now);
                intent_set(INTENT_OFF);
            }
            if (held >= BOOT_FACTORY_MS && s_boot_factory_done != press) {
                s_boot_factory_done = press;
                power_set(PWR_PEEK, now);
                factory_reset(now);
            }
        }

        // A press that turned the button on (peek -> on) isn't a game press. One that brought it back from auto-off is:
        // the game never stopped, and whoever pressed it has seen its flash and may be capturing it.
        if (prev_pwr != PWR_ON && prev_pwr != PWR_AUTO && s_pwr == PWR_ON && s_face.state) ignore_face = true;
        prev_pwr = s_pwr;
        if (ignore_face) {
            if (any_face) any_face = false;
            else ignore_face = false;
        }
        pwr_t pwr_before = s_pwr;  // a press that turns it on isn't a game press
        // (off, asleep since the last look with the lid closed: it was closed until its opening woke this pass)
        if (s_pwr == PWR_OFF && s_face.state && s_face_closed && !any_face) s_face.last_active_ms = now;
        s_face_closed = any_face;
        int fe = input_update(&s_face, any_face, now);
        if (fe > 0 && s_pwr == PWR_PEEK && s_intent == INTENT_SHIP) {
            // Peeking from shipping (USB appeared): a press starts shipping's own hold, dark, as it would without the
            // peek. (Taps here turned it on.)
            s_ship_next = SHIP_HOLD;
            s_ship_until = lp_now_ms() + SHIP_HOLD_MS;
            s_ship_bounces = 0;
            deep_sleep(DEEP_SHIP);
        }
        if (s_ask.on && s_pwr == PWR_PEEK) {
            if (fe > 0 && s_ask.went && ++s_ask.taps >= ASK_TAPS) {
                rec_user_on();
                power_set(PWR_ON, now);  // (too low to: the battery shows)
            }
        } else if (fe > 0 && s_pwr == PWR_PEEK) {
            s_peek_hold = true;
            if (++s_peek_presses >= PEEK_ON_PRESSES) {  // tapping away: wants it on
                rec_user_on();
                power_set(PWR_ON, now);
            }
        } else if (fe > 0 && s_pwr == PWR_OFF) s_off_press = true;
        if (fe > 0) s_press_woke = false;
        if (fe > 0 && s_pwr == PWR_AUTO) {  // straight back, still ticking, and the press counts
            rec_user_on();
            power_set(PWR_ON, now);
            pwr_before = s_pwr;
            s_press_woke = true;
        }
        if (s_pwr != PWR_OFF || !s_face.state) s_off_press = false;
        if (s_off_press && input_held_ms(&s_face) >= OFF_PEEK_HOLD_MS) {
            s_off_press = false;
            power_set(PWR_PEEK, now);
            ask_start(now);
        }
        if (s_pwr == PWR_ON && pwr_before == PWR_ON) {
            if (fe > 0) {
                on_face_press(now);
                activity(now);
            }
            if (s_face.state) hold_progress(now, input_held_ms(&s_face));
            if (s_lid_off_request) {
                s_lid_off_request = false;
                switch_off(now);
            }
            if (fe < 0) {
                on_face_release(s_face.last_active_ms - s_face.press_ms);
                activity(now);
            }
        }

        // The radio starts once it's on, auto-off or off (off keeps slow legacy adverts for the page), never
        // for a peek: a wake that peeks and sleeps again (shipping, a low cell) never advertises, and every
        // decision to deep-sleep at a start is made before the first pass.
        if (!s_radio && !s_radio_block && s_pwr != PWR_PEEK && batt_level() < BATT_DEAD &&
            (int32_t)(now - s_radio_not_before) >= 0)
            radio_start();
        if (s_radio) {
            ble_service(now);
            mesh_setting_update();
            mesh_tick(now);
            slog_tick(now, mesh_net_ms64(), s_pwr == PWR_ON || s_pwr == PWR_AUTO, batt_level() < BATT_DEAD);
            scan_trace_drain(mesh_net_ms64());
            usb_debug_tick(now);
            stats_power(s_pwr == PWR_AUTO ? STATS_AUTO : s_pwr == PWR_OFF ? STATS_OFF : STATS_ON, s_usb_lock_held);
            stats_log(now);
        }
        if (s_factory_off_at && (int32_t)(now - s_factory_off_at) >= 0) {
            s_factory_off_at = 0;
            switch_off(now);  // the off sound, peripherals down
            intent_set(INTENT_SHIP);  // kept through every wake but a press or command that turns it on
            deep_sleep(DEEP_SHIP);
        }
        if (s_ident_len && (int32_t)(now - s_ident_at) >= 0) identify_start(s_ident_at, s_ident_len);
        if (s_owner != s_owned_last) {
            s_owned_last = s_owner;
            s_owned_since = now | 1;  // (local ms; never 0: that's "unknown")
        }
        // Network time jumping forward (syncing to a button further ahead) changes nothing here but the stamps
        // (other buttons' are worked out in local ms when they're used). The timeline logs it once it comes to 1 s.
        take_jumps();
        if (!s_tl_on && s_radio && mesh_id()) tl_start();
        // A hold that ended without a release (it went off or out of the game meanwhile): its result now.
        if (s_tl_hold && (!s_face.state || s_pwr != PWR_ON)) tl_result(s_face.last_active_ms - s_face.press_ms);
        tl_watch(0);
        if (in_line() && (s_pwr == PWR_ON || s_pwr == PWR_AUTO) && s_winner < 0) line_watch(now);
        if (s_form.on && s_form.dirty && s_tl_on) form_update(now);
        if (s_tl_on) form_tick(now), line_drop_gone(now);
        game_tick(now, dt);
        if (s_tl_on) {
            static uint32_t next_st;
            if ((int32_t)(now - next_st) >= 0) {
                next_st = now + 1000;
                tl_status(false);
                tl_conns(false);
            }
        }
        usb_replug(now);
        if (s_reboot_at && (int32_t)(now - s_reboot_at) >= 0 && !s_usb_detach_at && !s_usb_attach_at) {
            mesh_flush();
            slog_flush();
            esp_restart();
        }
        if (s_loader_at && (int32_t)(now - s_loader_at) >= 0) {
            s_loader_at = 0;
            mesh_flush();
            slog_flush();
            if (update_boot_loader()) {
                periph_power(false);  // (on USB the LEDs would keep their last frame)
                esp_restart();
            }
        }
        update_tick(now, s_radio);
        if (s_pwr == PWR_ON) countdown_blips();
        // Final minute of a countdown: keep the speaker awake so the blips are on time.
        int32_t tw = s_owner >= 0 ? to_win_ms(s_owner) : -1;
        audio_keep_awake(s_pwr == PWR_ON && s_running && s_winner < 0 && s_cfg.show_numbers && tw >= 0 && tw <= 61000);

        // USB presence is a digital read every pass. The ADC runs only while on (or peeking), and for
        // VBUS while off only when USB is there: off on battery, nothing is converted.
        bool was_usb = s_usb;
        s_usb = sense_vbus_present();
        if (was_usb != s_usb) batt_forget();  // charging lifts the terminal voltage, and it falls when USB goes: start again
        pwr_en_apply();  // charging hold follows USB and the battery level
        volume_apply();  // the USB-full cap follows USB and the battery estimate
        // No sound at all in dead or overdischarge: the speaker is the largest load, on a cell that can't take it.
        static bool muted;
        if ((batt_level() >= BATT_DEAD) != muted) {
            muted = !muted;
            if (muted) audio_set_allowed(false);
        }
        if (!s_usb) s_vbus_mv = 0;
        temp_tick(now);
        if ((int32_t)(now - next_adc) >= 0) {
            next_adc = now + 250;
            if (s_periph_on && BOARD_HAS_VSYS_SENSE) s_vsys_mv = sense_vsys_mv();
            if (s_periph_on || s_usb) s_vbus_mv = sense_vbus_mv();
        }
        usb_lock_update(now);
        serial_cmd_poll(now);
        if (s_pwr == PWR_OFF) power_tick_off(now);
        else if (s_pwr == PWR_AUTO) power_tick_auto(now);
        else power_tick_on(now);

        if (s_sched_adopt) {  // (a newer radio schedule in another node's settings: this node's too, and logged)
            s_sched_adopt = false;
            if (sched_newer(s_sched_heard.sched_ms, s_sched_heard.sched_by, s_cfg.sched_ms, s_cfg.sched_by)) {
                sched_copy(&s_cfg, &s_sched_heard);
                config_sanitise(&s_cfg);
                config_save(&s_cfg);
                ble_publish_config(&s_cfg, sizeof s_cfg);
                scan_apply();
                tl_settings();
                sched_log("from another node", &s_cfg);
            }
        }
        if ((int32_t)(now - next_ble) >= 0) {
            next_ble = now + (s_pwr == PWR_OFF || s_pwr == PWR_AUTO ? 1000 : STATE_PUBLISH_MS);
            publish_state(now);
        }
        if (s_periph_on) {
            if ((int32_t)(now - next_led) >= 0) {
                next_led = now + 20;
                render_leds(now);
            }
            if ((int32_t)(now - next_refresh) >= 0) {
                next_refresh = now + 2000;
                display_force_refresh();
            }
            // The capture's dark starts and ends on the next pass on the displays too, not on their 20 Hz grid.
            static bool was_dark;
            if (capture_dark() != was_dark) {
                was_dark = !was_dark;
                next_disp = next_led = now;
            }
            // Identify's flashes: on their edges too (identify all is a check of the network clocks).
            static int ident_was;
            int ident_now = identifying(now) ? 1 + ident_lit(now) : 0;
            if (ident_now != ident_was) {
                ident_was = ident_now;
                next_disp = next_led = now;
            }
            // The blinks' edges: a pass a little before one (a BLE event, a ranging turn) used to put the displays' next
            // turn after it, so that edge showed up to 60 ms late (seen as an uneven colon, 2026-12-31).
            static uint32_t half_was;
            if (now / BLINK_HALF_MS != half_was) {
                half_was = now / BLINK_HALF_MS;
                next_disp = next_led = now;
            }
            static bool blank_was;  // (the distance mode's dark after a ranging window: on its edges too)
            if (dist_blank(now) != blank_was) {
                blank_was = !blank_was;
                next_disp = now;
            }
            if ((int32_t)(now - next_disp) >= 0) {
                next_disp = now + 50;
                render_displays(now);
            }
        }
#if BOARD_IDENT_ON_STAT_LED
        {
            // Identify's flashes on the status LED, the board's only light (whatever the power state); after it,
            // the LED back to the awake LED's level (lit: awake now) or off.
            static int was = -1;
            int want = identifying(now) ? ident_lit(now) : -1;
            if (want != was) {
                was = want;
                s_stat_ident = want >= 0;
                gpio_set_level(PIN_STAT_LED, STAT_LED_LEVEL(want >= 0 ? want : s_awake_led));
            }
        }
#endif
        if ((int32_t)(now - next_status) >= 0) {
            next_status = now + (s_pwr == PWR_OFF || s_pwr == PWR_AUTO ? 10000 : 1000);
            status_line(now);
        }
        game_save();
        mesh_time_save();
        diag_beat((uint8_t)s_pwr, (uint8_t)((on_usb() ? DIAG_F_USB : 0) | (s_periph_on ? DIAG_F_PERIPH : 0) |
                                            (s_pwr_en_level ? DIAG_F_PWREN : 0) | (s_last_sound == now ? DIAG_F_AUDIO : 0) |
                                            (s_radio ? DIAG_F_RADIO : 0) | (s_usb_lock_held ? DIAG_F_USB_LOCK : 0) |
                                            (usb_serial_jtag_is_connected() ? DIAG_F_USB_HOST : 0)));
        lp_wdt_set(s_pwr != PWR_OFF);
        if (s_radio && ble_buf_starved(now)) {  // (see ble.c: a pool that empty hasn't come back)
            ESP_LOGE(TAG, "NimBLE buffers or controller room: none for 30 s (%d links, controller credits %d): restarting",
                     ble_connections(), ble_acl_credits());
            diag_ev(DEV_STARVED, (uint8_t)ble_connections(), (uint16_t)ble_acl_credits());
            vTaskDelay(pdMS_TO_TICKS(50));
            restart_keeping_game();
        }
        int test = diag_test_take();
        if (test) diag_test_run(test);
    }
}

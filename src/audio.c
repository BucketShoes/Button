#include "audio.h"
#include "adpcm.h"
#include "board.h"
#include "diag.h"
#include <math.h>
#include <stdbool.h>
#include <string.h>
#include "esp_partition.h"
#include "driver/i2s_pdm.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"

#if BOARD_HAS_AUDIO

static const char *TAG = "audio";

#define MASTER_DEFAULT 65536 // Q16 master gain (65536 = full); set by audio_set_volume. Loud is the point (contact sport,
                             // yelling). The FS-1540 is rated 0.5 W and on USB-only the
                             // 400 mA charger feeds LEDs + amp, so VSYS may sag on peaks.

#define SR    SYNTH_SR     // 32 kHz, fixed (the PDM never changes rate); the clip must match
#define BLOCK SYNTH_BLOCK  // 10 ms

#define CMD_PCM (-1)  // a cmd_t slot: the clip (n 1 start, 0 stop)
typedef struct {
    int slot;           // SLOT_*, or CMD_PCM
    const note_t *notes;
    int n;
    uint32_t from;      // ms into it to start at
    int64_t at_us;      // esp_timer time to start at, to the sample (0: as soon as possible)
    bool deferred;      // a stop moved on to MIN_PLAY_US of audible sound (see apply_at)
} cmd_t;
// A sound that's stopped soon after it starts (a hold let go early) still plays MIN_PLAY_US of audible sound:
// from its start, or, if the amp has only just turned on, from AMP_READY_US after that (the amp's datasheet
// start-up is 165-230 ms; before that, samples go out but may not be heard). s_audible: when each slot's
// sound became (or becomes) audible.
#define MIN_PLAY_US  100000
#define AMP_READY_US 250000
static int64_t s_audible[SLOT_COUNT];
static int64_t s_amp_ready_us;
#define PEND_MAX 16
static cmd_t s_pend[PEND_MAX];  // taken from the queue, waiting for their start (audio task only)
static volatile int s_npend;


static i2s_chan_handle_t s_tx;
static QueueHandle_t s_q;
static int16_t s_buf[BLOCK];
static volatile int32_t s_master = MASTER_DEFAULT;

// Clip state. s_pcm_req is set by other tasks, consumed by the audio task.
static const esp_partition_t *s_pcm_part;
static uint32_t s_pcm_count;
static uint32_t s_pcm_bits;  // 16: PCM16; 2..6: ADPCM (adpcm.h)
static uint32_t s_pcm_pos;
static volatile bool s_pcm_playing;
static volatile int s_pcm_req;  // 1: a start asked for, not applied yet (for audio_pcm_playing)
static int16_t s_dec[ADPCM_BLOCK];     // the decoded ADPCM block s_dec_blk
static uint32_t s_dec_blk = UINT32_MAX;

static void pcm_init(void)
{
    s_pcm_part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, (esp_partition_subtype_t)0x40, "audio");
    if (!s_pcm_part) {
        ESP_LOGW(TAG, "no audio partition");
        return;
    }
    uint8_t hdr[16];
    if (esp_partition_read(s_pcm_part, 0, hdr, sizeof hdr) != ESP_OK || memcmp(hdr, "PCM1", 4) != 0) {
        ESP_LOGW(TAG, "audio partition empty (flash it with the upload_audio target)");
        s_pcm_part = NULL;
        return;
    }
    uint32_t rate, count, fmt;
    memcpy(&rate, hdr + 4, 4);
    memcpy(&count, hdr + 8, 4);
    memcpy(&fmt, hdr + 12, 4);
    uint32_t bits = fmt ? fmt : 16;
    uint64_t bytes = bits == 16 ? (uint64_t)count * 2
                                : (uint64_t)((count + ADPCM_BLOCK - 1) / ADPCM_BLOCK) * ADPCM_BLOCK_BYTES(bits);
    if (rate != SR || count == 0 || (bits != 16 && (bits < 2 || bits > 6)) || 16 + bytes > s_pcm_part->size) {
        ESP_LOGW(TAG, "audio clip header bad (rate %lu, samples %lu, format %lu)", (unsigned long)rate,
                 (unsigned long)count, (unsigned long)fmt);
        s_pcm_part = NULL;
        return;
    }
    s_pcm_count = count;
    s_pcm_bits = bits;
    ESP_LOGI(TAG, "audio clip: %lu samples, %.1f s, %s%lu", (unsigned long)count, count / (float)SR,
             bits == 16 ? "PCM" : "ADPCM", (unsigned long)bits);
}

// The next n samples of the clip from s_pcm_pos into out. False if the flash read fails.
static bool pcm_read(int16_t *out, uint32_t n)
{
    if (s_pcm_bits == 16) return esp_partition_read(s_pcm_part, 16 + s_pcm_pos * 2, out, n * 2) == ESP_OK;
    static uint8_t raw[ADPCM_BLOCK_BYTES(6)];
    uint32_t len = ADPCM_BLOCK_BYTES(s_pcm_bits);
    for (uint32_t i = 0; i < n;) {
        uint32_t pos = s_pcm_pos + i, b = pos / ADPCM_BLOCK, off = pos % ADPCM_BLOCK;
        if (b != s_dec_blk) {
            if (esp_partition_read(s_pcm_part, 16 + (size_t)b * len, raw, len) != ESP_OK) return false;
            adpcm_decode_block(raw, (int)s_pcm_bits, s_dec);
            s_dec_blk = b;
        }
        uint32_t take = ADPCM_BLOCK - off;
        if (take > n - i) take = n - i;
        memcpy(out + i, s_dec + off, take * 2);
        i += take;
    }
    return true;
}

// The next count samples of the clip, added into acc.
static void pcm_mix(int32_t *acc, int count)
{
    if (!s_pcm_playing) return;
    static int16_t tmp[BLOCK];
    uint32_t n = s_pcm_count - s_pcm_pos;
    if (n > (uint32_t)count) n = count;
    if (!pcm_read(tmp, n)) {
        s_pcm_playing = false;
        return;
    }
    for (uint32_t i = 0; i < n; i++) acc[i] += tmp[i];
    s_pcm_pos += n;
    if (s_pcm_pos >= s_pcm_count) s_pcm_playing = false;
}

static TaskHandle_t s_task;

// A group of starts from one task (audio_start_at): they all get its time.
static int64_t s_group_at;
static TaskHandle_t s_group_task;
static int64_t group_at(void) { return s_group_task && s_group_task == xTaskGetCurrentTaskHandle() ? s_group_at : 0; }

static void send(cmd_t c)
{
    if (!s_q) return;
    xQueueSend(s_q, &c, 0);
    if (s_task) xTaskNotifyGive(s_task);
}

bool audio_pcm_available(void) { return s_pcm_part != NULL; }
void audio_pcm_start(void)
{
    if (!s_pcm_part) return;
    s_pcm_req = 1;  // (playing, as far as audio_pcm_playing goes, from now)
    send((cmd_t){.slot = CMD_PCM, .n = 1, .at_us = group_at()});
}
void audio_pcm_stop(void)
{
    s_pcm_req = 0;
    send((cmd_t){.slot = CMD_PCM, .n = 0});
}
bool audio_pcm_playing(void) { return s_pcm_playing || s_pcm_req == 1; }

// Sounds start at their time to the sample: each block's first sample has a known playout time (block_time),
// so a start falls at its sample within the block, and the block is rendered in parts around it. A stop for a
// slot (or the clip) also drops a start waiting there for a set time; a new start drops a stop waiting there.
static bool is_stop(const cmd_t *c) { return c->slot == CMD_PCM ? !c->n : !c->notes || c->n <= 0; }

// Apply c, which plays from t (esp_timer time of its sample). False: a stop that's too soon, moved on (c->at_us).
static bool apply_at(cmd_t *c, int64_t t)
{
    if (c->slot != CMD_PCM && is_stop(c) && !c->deferred && t && s_audible[c->slot] + MIN_PLAY_US > t) {
        c->deferred = true;
        c->at_us = s_audible[c->slot] + MIN_PLAY_US;
        return false;
    }
    if (c->slot != CMD_PCM) {
        synth_play_from(c->slot, c->notes, c->n, c->from);
        if (!is_stop(c)) s_audible[c->slot] = t > s_amp_ready_us ? t : s_amp_ready_us;
    } else if (c->n && s_pcm_part) {
        s_pcm_pos = 0;
        s_pcm_playing = true;
        s_pcm_req = 0;
    } else {
        s_pcm_playing = false;
    }
    return true;
}

static void pend_take(void)
{
    cmd_t c;
    while (xQueueReceive(s_q, &c, 0) == pdTRUE) {
        bool stop = is_stop(&c);
        int k = 0;
        for (int i = 0; i < s_npend; i++) {
            const cmd_t *p = &s_pend[i];
            bool drop = p->slot == c.slot && (stop ? !is_stop(p) && p->at_us : is_stop(p));
            if (!drop) s_pend[k++] = *p;
        }
        s_npend = k;
        if (s_npend == PEND_MAX) {  // (full: the oldest goes now)
            s_pend[0].deferred = true;
            apply_at(&s_pend[0], 0);
            memmove(s_pend, s_pend + 1, sizeof(cmd_t) * --s_npend);
        }
        s_pend[s_npend++] = c;
    }
}

// Where in the block starting at t0 (its first sample's playout time; 0: unknown) c starts: 0 for as soon as
// possible or late (it plays at once: there's no deadline), BLOCK or more for a later block.
static int64_t start_offset(const cmd_t *c, int64_t t0)
{
    if (!c->at_us || !t0 || c->at_us <= t0) return 0;
    return (c->at_us - t0) * SR / 1000000;
}

static void render_block(int64_t t0)
{
    pend_take();
    static int32_t acc[BLOCK];
    memset(acc, 0, sizeof acc);
    for (int done = 0;;) {
        int best = -1;
        int64_t at = BLOCK;
        for (int i = 0; i < s_npend; i++) {  // the earliest start in this block (in order among equals)
            int64_t o = start_offset(&s_pend[i], t0);
            if (o < at) best = i, at = o;
        }
        pcm_mix(acc + done, (int)at - done);
        synth_render_n(acc + done, (int)at - done);
        done = (int)at;
        if (best < 0) break;
        if (apply_at(&s_pend[best], t0 + at * 1000000 / SR))
            memmove(s_pend + best, s_pend + best + 1, sizeof(cmd_t) * (--s_npend - best));
    }
    for (int i = 0; i < BLOCK; i++) s_buf[i] = synth_out(acc[i], s_master);
}

// When each block plays. The DMA is a ring of DMA_DESC buffers of DMA_FRAMES samples, sent round and round. The
// driver hands each buffer back as it's sent (on_sent, in order), and i2s_channel_write fills the ones handed
// back, in that order; a buffer filled then is sent again one ring later, DMA_DESC - 1 buffers after the end
// of its last sending. s_ring mirrors the driver's queue of handed-back buffers with the time each was sent (and
// drops its oldest when the driver does, on_ovf). A block waits until its buffers are handed back, so their
// times are known before it's rendered, and the write doesn't wait. (The same on every button, so their sounds
// line up to the sample, as well as their network clocks agree.)
#define DMA_DESC   6
#define DMA_FRAMES (SR / 200)  // 5 ms
#define DMA_BUF_US (1000000LL * DMA_FRAMES / SR)
#define RING 8                 // > DMA_DESC: the driver's queue holds DMA_DESC - 1
static portMUX_TYPE s_ring_mux = portMUX_INITIALIZER_UNLOCKED;
static int64_t s_ring[RING];
static uint32_t s_ring_head, s_ring_tail;
static SemaphoreHandle_t s_freed;  // counts s_ring

static bool IRAM_ATTR on_sent(i2s_chan_handle_t h, i2s_event_data_t *e, void *ctx)
{
    int64_t t = esp_timer_get_time();
    portENTER_CRITICAL_ISR(&s_ring_mux);
    if (s_ring_tail - s_ring_head < RING) s_ring[s_ring_tail++ % RING] = t;
    portEXIT_CRITICAL_ISR(&s_ring_mux);
    BaseType_t woke = pdFALSE;
    xSemaphoreGiveFromISR(s_freed, &woke);
    return woke == pdTRUE;
}

static bool IRAM_ATTR on_ovf(i2s_chan_handle_t h, i2s_event_data_t *e, void *ctx)
{
    portENTER_CRITICAL_ISR(&s_ring_mux);
    if (s_ring_tail != s_ring_head) s_ring_head++;
    portEXIT_CRITICAL_ISR(&s_ring_mux);
    BaseType_t woke = pdFALSE;
    xSemaphoreTakeFromISR(s_freed, &woke);
    return woke == pdTRUE;
}

static void ring_reset(void)  // (with the channel stopped)
{
    s_ring_head = s_ring_tail = 0;
    xQueueReset(s_freed);
}

// Wait for the next block's buffers; the playout time of its first sample.
static int64_t block_time(void)
{
    for (int i = 0; i < BLOCK / DMA_FRAMES; i++) xSemaphoreTake(s_freed, portMAX_DELAY);
    portENTER_CRITICAL(&s_ring_mux);
    int64_t t = s_ring[s_ring_head % RING];
    portEXIT_CRITICAL(&s_ring_mux);
    return t + (DMA_DESC - 1) * DMA_BUF_US;
}

static void block_write(void)
{
    size_t w;
    i2s_channel_write(s_tx, s_buf, sizeof s_buf, &w, portMAX_DELAY);
    portENTER_CRITICAL(&s_ring_mux);
    s_ring_head += BLOCK / DMA_FRAMES;
    if ((int32_t)(s_ring_tail - s_ring_head) < 0) s_ring_head = s_ring_tail;
    portEXIT_CRITICAL(&s_ring_mux);
}



// Power: amp and PDM both stop QUIET_MS after the last sound (a running PDM
// holds a lock that stops the chip light-sleeping), unless main asks to keep
// them awake (final minute of a countdown). Waking takes a fixed time, so
// the first sound of an interaction is always late by the same amount, and
// nothing is lost: sounds wait in the queue until the speaker is ready.
//   The amp is never on while the PDM starts or stops. What the pin does
//   while the channel is stopped isn't documented: if it sits at a rail,
//   that's a full-scale DC step into the speaker. So the PDM runs
//   PDM_SETTLE_MS before the amp turns on, and the amp is off AMP_OFF_MS
//   before the PDM stops. Normally the amp has been off far longer than that
//   anyway (it takes 165-230 ms to start); these cover quick off/on changes.
//   Then AMP_WAKE_MS of silence covers the amp's own turn-on, so the sound
//   isn't cut short. If the start of sounds is still clipped, raise
//   AMP_WAKE_MS; if nothing is clipped, try lowering it.
// Light-sleep wake itself is well under 1 ms; it isn't part of this.
#define QUIET_MS      1100
#define AMP_WAKE_MS   120
#define PDM_SETTLE_MS 10  // the PDM running (at its midpoint) before the amp turns on
#define AMP_OFF_MS    20  // the amp off before the PDM stops

static volatile bool s_allowed = true;  // false while VSYS is off (powered down)
static volatile bool s_keep_awake;
static bool s_i2s_on, s_amp_on;

static bool busy(void)
{
    if (s_pcm_playing || s_pcm_req == 1 || s_npend || uxQueueMessagesWaiting(s_q)) return true;
    if (synth_busy()) return true;
    return false;
}

bool audio_busy(void) { return busy(); }

static void amp(bool on)
{
    if (on == s_amp_on) return;
    s_amp_on = on;
    gpio_set_level(PIN_AMP_EN, on);
}

// Queue ms of silence. Latency is set by what's queued ahead of a sound, not
// by waiting, so the sound written next starts exactly this much later.
static void write_zeros_ms(int ms)
{
    for (int i = 0; i < ms / 10; i++) {
        block_time();
        memset(s_buf, 0, sizeof s_buf);
        block_write();
    }
}

static void wake(void)
{
    if (s_i2s_on && s_amp_on) return;
    if (!s_i2s_on) {
        ring_reset();
        i2s_channel_enable(s_tx);  // (auto_clear: the DMA sends zeros, the PDM's midpoint, until data comes)
        s_i2s_on = true;
        vTaskDelay(pdMS_TO_TICKS(PDM_SETTLE_MS) + 1);  // (+1: at least that long, whatever the tick phase)
    }
    amp(true);
    s_amp_ready_us = esp_timer_get_time() + AMP_READY_US;
    write_zeros_ms(AMP_WAKE_MS);
}

static void i2s_off(void)
{
    if (s_amp_on) {
        amp(false);
        if (s_i2s_on) vTaskDelay(pdMS_TO_TICKS(AMP_OFF_MS) + 1);
    }
    if (!s_i2s_on) return;
    i2s_channel_disable(s_tx);
    s_i2s_on = false;
}

static void audio_task(void *arg)
{
    uint32_t quiet_ms = 0;
    for (;;) {
        if (!s_allowed) {
            i2s_off();
            cmd_t c;
            while (xQueueReceive(s_q, &c, 0) == pdTRUE) {}  // drop sounds while powered down
            s_npend = 0;
            synth_stop_all();
            s_pcm_playing = false;
            s_pcm_req = 0;
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            continue;
        }
        if (!s_i2s_on && !busy() && !s_keep_awake) {
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);  // sleep until audio_play / pcm start / keep awake
            continue;
        }
        if (busy() || s_keep_awake) {
            quiet_ms = 0;
            wake();  // no-op when already awake
        }
        render_block(block_time());
        block_write();
        if (!busy() && !s_keep_awake) {
            quiet_ms += 10;
            if (quiet_ms >= QUIET_MS) i2s_off();  // amp first, then PDM
        }
    }
}

void audio_keep_awake(bool on)
{
    if (on == s_keep_awake) return;
    s_keep_awake = on;
    if (on && s_task) xTaskNotifyGive(s_task);
}

void audio_init(void)
{
    synth_init();

    gpio_config_t io = {
        .pin_bit_mask = 1ULL << PIN_AMP_EN,
        .mode = GPIO_MODE_OUTPUT,
    };
    gpio_config(&io);
    gpio_set_level(PIN_AMP_EN, 0);

    s_q = xQueueCreate(16, sizeof(cmd_t));
    pcm_init();

    i2s_chan_config_t cc = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    cc.auto_clear = true;  // underrun -> zeros -> 50% PDM -> silence
    // 6 x 5 ms DMA buffers (the IDF default): 30 ms of margin against the task
    // being held up. It only adds latency to sounds that start while already awake.
    cc.dma_desc_num = 6;
    cc.dma_frame_num = SR / 200;
    ESP_ERROR_CHECK(i2s_new_channel(&cc, &s_tx, NULL));

    i2s_pdm_tx_config_t pc = {
        .clk_cfg = I2S_PDM_TX_CLK_DAC_DEFAULT_CONFIG(SR),
        .slot_cfg = I2S_PDM_TX_SLOT_DAC_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO),
        .gpio_cfg = {
            .clk = I2S_GPIO_UNUSED,
            .dout = PIN_PDM,
            .dout2 = I2S_GPIO_UNUSED,
            .invert_flags = {.clk_inv = false},
        },
    };
    ESP_ERROR_CHECK(i2s_channel_init_pdm_tx_mode(s_tx, &pc));
    s_freed = xSemaphoreCreateCounting(RING, 0);
    i2s_event_callbacks_t cbs = {.on_sent = on_sent, .on_send_q_ovf = on_ovf};
    ESP_ERROR_CHECK(i2s_channel_register_event_callback(s_tx, &cbs, NULL));

    xTaskCreate(audio_task, "audio", 6144, NULL, 10, &s_task);
    ESP_LOGI(TAG, "PDM audio on IO%d at %d Hz (amp and PDM on demand)", PIN_PDM, SR);
}

void audio_set_allowed(bool on)
{
    s_allowed = on;
    if (s_task) xTaskNotifyGive(s_task);
}

void audio_play(int slot, const note_t *notes, int n) { audio_play_from(slot, notes, n, 0); }
void audio_play_from(int slot, const note_t *notes, int n, uint32_t ms)
{
    if (slot < 0 || slot >= SLOT_COUNT) return;
    diag_ev(DEV_SOUND, (uint8_t)slot, (uint16_t)n);
    send((cmd_t){.slot = slot, .notes = notes, .n = n, .from = ms, .at_us = notes && n > 0 ? group_at() : 0});
}

void audio_stop(int slot) { audio_play(slot, NULL, 0); }

void audio_start_at(int64_t at_us)
{
    s_group_at = at_us;
    s_group_task = at_us ? xTaskGetCurrentTaskHandle() : NULL;
}

void audio_set_volume(int v)
{
    // Percent: 0 = mute, 1..100 = -40 dB .. 0 dB, evenly spaced in dB (loudness, not amplitude), and on
    // past 100 at the same 0.4 dB a step: 125 = +10 dB, where the loud parts sit in the soft knee above -3 dBFS.
    if (v <= 0) {
        s_master = 0;
        return;
    }
    if (v > VOLUME_MAX) v = VOLUME_MAX;
    s_master = (int32_t)(65536.0f * powf(10.0f, (v / 100.0f - 1.0f) * 2.0f));
}

#else
// No speaker on this board: sounds are dropped (the synth is still set up for whatever reads its tables).
void audio_init(void) { synth_init(); }
void audio_play(int slot, const note_t *notes, int n) {}
void audio_play_from(int slot, const note_t *notes, int n, uint32_t ms) {}
void audio_stop(int slot) {}
void audio_set_volume(int v) {}
void audio_set_allowed(bool on) {}
bool audio_busy(void) { return false; }
void audio_keep_awake(bool on) {}
void audio_start_at(int64_t at_us) {}
bool audio_pcm_available(void) { return false; }
void audio_pcm_start(void) {}
void audio_pcm_stop(void) {}
bool audio_pcm_playing(void) { return false; }
#endif

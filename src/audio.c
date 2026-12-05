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
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_timer.h"

static const char *TAG = "audio";

#define MASTER_DEFAULT 65536 // Q16 master gain (65536 = full); set by audio_set_volume. Loud is the point (contact sport,
                             // yelling). The FS-1540 is rated 0.5 W and on USB-only the
                             // 400 mA charger feeds LEDs + amp, so VSYS may sag on peaks.

#define SR    SYNTH_SR     // the synth's rate, and the PDM's except while a clip at another rate plays
#define BLOCK SYNTH_BLOCK  // 10 ms

typedef struct {
    int slot;
    const note_t *notes;
    int n;
} cmd_t;


static i2s_chan_handle_t s_tx;
static QueueHandle_t s_q;
static int16_t s_buf[BLOCK];
static volatile int32_t s_master = MASTER_DEFAULT;

// ---- Clips: the bank in the "audio" partition (tools/audio_bank.c; an old single "PCM1" clip still plays) ----
// A clip plays at its own rate: the PDM is switched to it (48 kHz otherwise), so 32 vs 48 kHz is the real
// hardware path. The synth is muted while the PDM isn't at SYNTH_SR (it would play at the wrong pitch).
// Clips are raw: scaled by the volume and hard-limited at full scale, never through the synth's soft knee, so at
// 100 % volume or less they reach the PDM exactly as the tools made them.
// Starting a clip while one plays can keep the time position (A/B switching); test clips loop until stopped.
#define MAX_CLIPS 127

typedef struct {
    uint32_t data;  // partition offset of the samples / ADPCM blocks
    uint32_t rate, samples;
    uint8_t bits;   // 16 PCM, 2..6 ADPCM
} clip_t;

static const esp_partition_t *s_part;
static clip_t s_clips[MAX_CLIPS];
static int s_nclips;
// Requests from other tasks, consumed by the audio task: 0 none, -1 stop, else (index + 1) | CLIP_LOOP | CLIP_KEEP.
#define CLIP_LOOP (1 << 16)
#define CLIP_KEEP (1 << 17)
static volatile int32_t s_clip_req;
static volatile bool s_clip_on;
// Audio task only:
static int s_cur = -1;
static uint32_t s_pos;
static bool s_loop;
static int32_t s_blk = -1;  // the ADPCM block in s_dec
static int16_t s_dec[ADPCM_BLOCK];
static uint32_t s_rate = SR;  // the PDM's rate now

static bool rate_ok(uint32_t r)  // what the DAC-mode PDM clock config can do (up_sample_fs = r / 100 <= 480)
{
    return r >= 8000 && r <= 48000 && r % 100 == 0 && 960 % (r / 100) == 0;
}

static void clip_add(uint32_t off)
{
    uint8_t h[16];
    if (s_nclips >= MAX_CLIPS || esp_partition_read(s_part, off, h, sizeof h) != ESP_OK) return;
    clip_t c = {.data = off + 16};
    memcpy(&c.rate, h + 4, 4), memcpy(&c.samples, h + 8, 4);
    c.bits = memcmp(h, "PCM1", 4) ? h[12] : 16;
    uint64_t bytes = c.bits == 16 ? (uint64_t)c.samples * 2
                                  : (uint64_t)(c.samples + ADPCM_BLOCK - 1) / ADPCM_BLOCK * ADPCM_BLOCK_BYTES(c.bits);
    bool ok = (!memcmp(h, "CLP1", 4) || !memcmp(h, "PCM1", 4)) && rate_ok(c.rate) && c.samples &&
              (c.bits == 16 || (c.bits >= 2 && c.bits <= 6)) && c.data + bytes <= s_part->size;
    if (!ok) {
        ESP_LOGW(TAG, "clip at 0x%lx is bad (rate %lu, %lu samples, %u bits)", (unsigned long)off,
                 (unsigned long)c.rate, (unsigned long)c.samples, c.bits);
        return;
    }
    s_clips[s_nclips++] = c;
    ESP_LOGI(TAG, "clip %d: %lu Hz, %u bits, %.1f s", s_nclips, (unsigned long)c.rate, c.bits,
             c.samples / (float)c.rate);
}

static void clips_init(void)
{
    s_part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, (esp_partition_subtype_t)0x40, "audio");
    uint8_t h[16];
    if (!s_part || esp_partition_read(s_part, 0, h, sizeof h) != ESP_OK) {
        ESP_LOGW(TAG, "no audio partition");
        return;
    }
    if (!memcmp(h, "PCM1", 4)) {
        clip_add(0);
    } else if (!memcmp(h, "BNK1", 4)) {
        uint32_t n;
        memcpy(&n, h + 4, 4);
        for (uint32_t i = 0; i < n && i < MAX_CLIPS; i++) {
            uint32_t off;
            if (esp_partition_read(s_part, 16 + i * 32, &off, 4) == ESP_OK) clip_add(off);
        }
    } else {
        ESP_LOGW(TAG, "audio partition empty (see README: a music clip)");
    }
}

static void clip_take_request(void)
{
    int32_t r = s_clip_req;
    if (!r) return;
    s_clip_req = 0;
    if (r < 0) {
        s_clip_on = false;
        s_cur = -1;
        return;
    }
    int i = (r & 0xFFFF) - 1;
    if (i < 0 || i >= s_nclips) return;
    uint32_t pos = 0;
    if ((r & CLIP_KEEP) && s_clip_on && s_cur >= 0) {  // the same moment in the other clip
        pos = (uint32_t)((uint64_t)s_pos * s_clips[i].rate / s_clips[s_cur].rate);
        if (pos >= s_clips[i].samples) pos %= s_clips[i].samples;
    }
    s_cur = i, s_pos = pos, s_loop = (r & CLIP_LOOP) != 0, s_blk = -1;
    s_clip_on = true;
}

// The next n samples of the playing clip (zeros after its end). False when there's none.
static bool clip_fill(int16_t *out, int n)
{
    if (!s_clip_on || s_cur < 0) return false;
    const clip_t *c = &s_clips[s_cur];
    int k = 0;
    while (k < n) {
        if (s_pos >= c->samples) {
            if (!s_loop) {
                s_clip_on = false;
                break;
            }
            s_pos = 0;
        }
        uint32_t m = n - k, left = c->samples - s_pos;
        if (m > left) m = left;
        if (c->bits == 16) {
            if (esp_partition_read(s_part, c->data + s_pos * 2, out + k, m * 2) != ESP_OK) break;
        } else {
            int32_t b = (int32_t)(s_pos / ADPCM_BLOCK);
            if (b != s_blk) {
                uint8_t raw[ADPCM_BLOCK_BYTES(6)];
                if (esp_partition_read(s_part, c->data + (uint32_t)b * ADPCM_BLOCK_BYTES(c->bits), raw,
                                       ADPCM_BLOCK_BYTES(c->bits)) != ESP_OK)
                    break;
                adpcm_decode_block(raw, c->bits, s_dec);
                s_blk = b;
            }
            uint32_t o = s_pos % ADPCM_BLOCK;
            if (m > ADPCM_BLOCK - o) m = ADPCM_BLOCK - o;
            memcpy(out + k, s_dec + o, m * 2);
        }
        k += m, s_pos += m;
    }
    if (k < n) {
        if (s_clip_on && s_pos < c->samples) s_clip_on = false;  // a read failed
        memset(out + k, 0, (n - k) * 2);
    }
    return true;
}

static TaskHandle_t s_task;

int audio_clip_count(void) { return s_nclips; }
void audio_clip_play(int index, bool loop, bool keep_time)
{
    if (index < 0 || index >= s_nclips) return;
    s_clip_req = (index + 1) | (loop ? CLIP_LOOP : 0) | (keep_time ? CLIP_KEEP : 0);
    if (s_task) xTaskNotifyGive(s_task);
}
void audio_clip_stop(void) { s_clip_req = -1; }
bool audio_clip_playing(void) { return s_clip_on || s_clip_req > 0; }

bool audio_pcm_available(void) { return s_nclips > 0; }
void audio_pcm_start(void) { audio_clip_play(0, false, false); }
void audio_pcm_stop(void) { audio_clip_stop(); }
bool audio_pcm_playing(void) { return audio_clip_playing(); }

static void render_block(void)
{
    cmd_t cmd;
    while (xQueueReceive(s_q, &cmd, 0) == pdTRUE) synth_play(cmd.slot, cmd.notes, cmd.n);
    static int32_t acc[BLOCK];
    static int16_t clip[BLOCK];
    memset(acc, 0, sizeof acc);
    bool have_clip = clip_fill(clip, BLOCK);
    synth_render(acc);
    bool synth_on = s_rate == SR;  // muted at another PDM rate (it would play at the wrong pitch)
    int32_t m = s_master;
    for (int i = 0; i < BLOCK; i++) {
        int32_t v = synth_on ? synth_out(acc[i], m) : 0;
        if (have_clip) v += (int32_t)(((int64_t)clip[i] * m) >> 16);
        s_buf[i] = (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v);
    }
}



// Power: amp and PDM both stop QUIET_MS after the last sound (a running PDM
// holds a lock that stops the chip light-sleeping), unless main asks to keep
// them awake (final minute of a countdown). Waking takes a fixed time, so
// the first sound of an interaction is always late by the same amount, and
// nothing is lost: sounds wait in the queue until the speaker is ready.
//   PDM and amp start together (the PDM midpoint settling through CIN1 can
//   give a small click; a click beats a longer delay). Then AMP_WAKE_MS of
//   silence covers the amp's own turn-on, so the sound isn't cut short.
//   If the start of sounds is still clipped, raise AMP_WAKE_MS; if nothing
//   is clipped, try lowering it.
// Light-sleep wake itself is well under 1 ms; it isn't part of this.
#define QUIET_MS      1100
#define AMP_WAKE_MS   120

static volatile bool s_allowed = true;  // false while VSYS is off (powered down)
static volatile bool s_keep_awake;
static bool s_i2s_on, s_amp_on;

static bool busy(void)
{
    if (s_clip_on || s_clip_req > 0 || uxQueueMessagesWaiting(s_q)) return true;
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
    memset(s_buf, 0, sizeof s_buf);
    size_t w;
    for (int i = 0; i < ms / 10; i++) i2s_channel_write(s_tx, s_buf, sizeof s_buf, &w, portMAX_DELAY);
}

static void wake(void)
{
    if (s_i2s_on && s_amp_on) return;
    if (!s_i2s_on) {
        i2s_channel_enable(s_tx);
        s_i2s_on = true;
    }
    amp(true);
    write_zeros_ms(AMP_WAKE_MS);
}

static void i2s_off(void)
{
    amp(false);
    if (!s_i2s_on) return;
    i2s_channel_disable(s_tx);
    s_i2s_on = false;
}

// Switch the PDM to another sample rate. The channel has to be stopped for that, so while it's running the amp
// is muted around it and woken again (AMP_WAKE_MS of silence, as at any wake): a gap, but no click.
static void set_rate(uint32_t r)
{
    if (r == s_rate) return;
    bool on = s_i2s_on;
    if (on) {
        amp(false);
        i2s_channel_disable(s_tx);
    }
    i2s_pdm_tx_clk_config_t clk = I2S_PDM_TX_CLK_DAC_DEFAULT_CONFIG(r);
    if (i2s_channel_reconfig_pdm_tx_clock(s_tx, &clk) == ESP_OK) {
        s_rate = r;
        ESP_LOGI(TAG, "PDM at %lu Hz", (unsigned long)r);
    }
    if (on) {
        i2s_channel_enable(s_tx);
        amp(true);
        write_zeros_ms(AMP_WAKE_MS);
    }
}

static void audio_task(void *arg)
{
    uint32_t quiet_ms = 0;
    for (;;) {
        if (!s_allowed) {
            i2s_off();
            cmd_t c;
            while (xQueueReceive(s_q, &c, 0) == pdTRUE) {}  // drop sounds while powered down
            synth_stop_all();
            s_clip_on = false;
            s_clip_req = 0;
            s_cur = -1;
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
            continue;
        }
        if (!s_i2s_on && !busy() && !s_keep_awake) {
            ulTaskNotifyTake(pdTRUE, portMAX_DELAY);  // sleep until audio_play / pcm start / keep awake
            continue;
        }
        clip_take_request();
        set_rate(s_clip_on && s_cur >= 0 ? s_clips[s_cur].rate : SR);  // no-op at the same rate
        if (busy() || s_keep_awake) {
            quiet_ms = 0;
            wake();  // no-op when already awake
        }
        render_block();
        size_t w;
        i2s_channel_write(s_tx, s_buf, sizeof(s_buf), &w, portMAX_DELAY);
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
    clips_init();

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

    xTaskCreate(audio_task, "audio", 6144, NULL, 10, &s_task);
    ESP_LOGI(TAG, "PDM audio on IO%d at %d Hz (amp and PDM on demand)", PIN_PDM, SR);
}

void audio_set_allowed(bool on)
{
    s_allowed = on;
    if (s_task) xTaskNotifyGive(s_task);
}

void audio_play(int slot, const note_t *notes, int n)
{
    if (slot < 0 || slot >= SLOT_COUNT || !s_q) return;
    diag_ev(DEV_SOUND, (uint8_t)slot, (uint16_t)n);
    cmd_t c = {.slot = slot, .notes = notes, .n = n};
    xQueueSend(s_q, &c, 0);
    if (s_task) xTaskNotifyGive(s_task);
}

void audio_stop(int slot) { audio_play(slot, NULL, 0); }

void audio_set_volume(int v)
{
    // Percent: 0 = mute, 1..100 = -40 dB .. 0 dB, evenly spaced in dB (loudness, not amplitude), and on
    // past 100 at the same 0.4 dB a step: 125 = +10 dB, where the loud parts sit in the soft knee above -2 dBFS.
    if (v <= 0) {
        s_master = 0;
        return;
    }
    if (v > VOLUME_MAX) v = VOLUME_MAX;
    s_master = (int32_t)(65536.0f * powf(10.0f, (v / 100.0f - 1.0f) * 2.0f));
}

// The audio device: the synth (synth.c) and the PCM clip -> I2S PDM (DAC line mode) on IO18 -> RC filter
// -> NS4150C. A task renders 10 ms blocks while anything plays and powers the amp and PDM down between.
// audio_play hands a sequence to the task (queued, so it is safe from any task).
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "synth.h"  // note_t, the waves and the slots


void audio_init(void);
void audio_play(int slot, const note_t *notes, int n);  // replaces whatever the slot was playing
void audio_play_from(int slot, const note_t *notes, int n, uint32_t ms);  // the same from ms into it (synth_play_from)
void audio_stop(int slot);
#define VOLUME_MAX 125
void audio_set_volume(int v);  // percent: 0 mute, 1..100 = -40..0 dB, up to VOLUME_MAX = +10 dB
void audio_set_allowed(bool on);  // false while VSYS is off: amp + PDM off, sounds dropped
bool audio_busy(void);            // anything playing or queued (the synth or the clip)
void audio_keep_awake(bool on);   // keep amp + PDM running (no wake delay), e.g. the last minute of a countdown
// The sounds this task starts next (audio_play, audio_pcm_start) start at at_us (esp_timer time), to the
// sample: on every button told the same time, they play together. Late (already past): at once. 0 ends that:
//   audio_start_at(t); play_something(); audio_start_at(0);
void audio_start_at(int64_t at_us);

// The clip in the "audio" flash partition (speaker / music test), mixed in before the master stage.
// Header "PCM1", u32 rate (must match SR in audio.c, 32000), u32 samples, u32 format, then the data:
// format 0 = int16 LE PCM; 2..6 = ADPCM at that many bits a sample, in blocks (adpcm.h).
bool audio_pcm_available(void);
void audio_pcm_start(void);
void audio_pcm_stop(void);
bool audio_pcm_playing(void);

#define AUDIO_PLAY(slot, arr) audio_play((slot), (arr), (int)(sizeof(arr) / sizeof((arr)[0])))

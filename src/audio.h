// The audio device: the synth (synth.c) and the clips -> I2S PDM (DAC line mode) on IO18 -> RC filter
// -> NS4150C. A task renders 10 ms blocks while anything plays and powers the amp and PDM down between.
// audio_play hands a sequence to the task (queued, so it is safe from any task).
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "synth.h"  // note_t, the waves and the slots


void audio_init(void);
void audio_play(int slot, const note_t *notes, int n);  // replaces whatever the slot was playing
void audio_stop(int slot);
#define VOLUME_MAX 125
void audio_set_volume(int v);  // percent: 0 mute, 1..100 = -40..0 dB, up to VOLUME_MAX = +10 dB
void audio_set_allowed(bool on);  // false while VSYS is off: amp + PDM off, sounds dropped
bool audio_busy(void);            // anything playing or queued (the synth or the clip)
void audio_keep_awake(bool on);   // keep amp + PDM running (no wake delay), e.g. the last minute of a countdown

// Clips in the "audio" flash partition: a bank (tools/audio_bank.c) or one old "PCM1" clip. Each plays at its
// own rate (the PDM switches to it; the synth is muted meanwhile) and raw: volume, then a hard limit at full
// scale, no soft knee. Starting one while another plays can keep the time position, for A/B tests.
int audio_clip_count(void);
void audio_clip_play(int index, bool loop, bool keep_time);
void audio_clip_stop(void);
bool audio_clip_playing(void);
// The music clip: the bank's first clip, once from the start.
bool audio_pcm_available(void);
void audio_pcm_start(void);
void audio_pcm_stop(void);
bool audio_pcm_playing(void);

#define AUDIO_PLAY(slot, arr) audio_play((slot), (arr), (int)(sizeof(arr) / sizeof((arr)[0])))

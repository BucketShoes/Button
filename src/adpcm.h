// ADPCM for the audio clip: IMA ADPCM generalised to 2..6 bits a sample (4 is standard IMA's quantiser), in
// blocks of ADPCM_BLOCK samples. Each block starts with the decoder state at that point (i16 predictor, u8 step
// index, u8 0), so a clip can be decoded from any block (seeking, starting part way).
// The state carries on across blocks (the header only records it), so the blocks cost nothing in quality.
//
//   block = 4-byte header + ADPCM_BLOCK * bits / 8 bytes of codes, packed LSB first;
//   code = sign << (bits - 1) | magnitude.
//
// Plain C, no ESP-IDF. The firmware decodes with it; tools/make_test_audio.py has a port of the encoder, checked
// to be bit-exact against this decoder (tools/adpcm_check.c).
#pragma once
#include <stdint.h>

#define ADPCM_BLOCK 256
#define ADPCM_BLOCK_BYTES(bits) (4 + ADPCM_BLOCK * (bits) / 8)

typedef struct {
    int32_t pred;
    int32_t idx;
} adpcm_state_t;

// Decode one block (header + codes) into ADPCM_BLOCK samples.
void adpcm_decode_block(const uint8_t *blk, int bits, int16_t *out);

// Encode ADPCM_BLOCK samples (pad a short last block with zeros) into blk, carrying st across blocks.
void adpcm_encode_block(adpcm_state_t *st, const int16_t *in, int bits, uint8_t *blk);
